#pragma once
/// @file

#include <cstddef>
#include <cstdint>
#include <functional>
#include <map>
#include <memory>
#include <optional>
#include <tuple>
#include <utility>

#include "donner/base/EcsRegistry.h"
#include "donner/base/Transform.h"
#include "donner/svg/components/RenderingInstanceComponent.h"
#include "donner/svg/renderer/RendererImage.h"
#include "donner/svg/renderer/RendererInterface.h"
#include "donner/svg/resources/FontManager.h"
#include "donner/svg/text/OpenTypeSvgGlyph.h"
#include "donner/svg/text/TextTypes.h"

namespace donner::svg {

/// Host paints inherited by the root of an SVG-in-OpenType glyph document.
struct OpenTypeSvgGlyphContextPaint {
  components::ResolvedPaintServer fill = PaintServer::None();    ///< Host computed fill.
  components::ResolvedPaintServer stroke = PaintServer::None();  ///< Host computed stroke.
  css::RGBA currentColor = css::RGBA::RGB(0, 0, 0);              ///< Host computed color property.
};

/**
 * Context paint of the glyphs of one text run: the span's own computed fill, stroke and color when
 * the span has them, including an explicit `none`, otherwise the text element's.
 *
 * @param element Paint of the text element.
 * @param text Text whose spans align with its runs.
 * @param runIndex Index of the run.
 */
[[nodiscard]] OpenTypeSvgGlyphContextPaint TextRunSvgGlyphContextPaint(
    const OpenTypeSvgGlyphContextPaint& element, const components::ComputedTextComponent& text,
    std::size_t runIndex);

/// Bounds every embedded SVG glyph document is held to. A document past any of them is
/// ineligible, and its glyph keeps the bitmap or outline the face supplies.
struct OpenTypeSvgGlyphLimits {
  /// Elements in the font's document, counting the root.
  static constexpr std::size_t kMaximumElements = 4096;
  /// Depth of the deepest element, the root being at depth one.
  static constexpr std::size_t kMaximumElementDepth = 64;
  /// Estimated bytes the parser may retain for lists, stylesheets and deferred geometry.
  static constexpr std::size_t kMaximumParsedPayloadBytes = 4 * 1024 * 1024;
  /// Bytes one parsed glyph document may retain across all resource kinds while cached.
  static constexpr std::size_t kMaximumRetainedBytes = 16 * 1024 * 1024;
  /// Parsed glyph documents one host document keeps for drawing.
  static constexpr std::size_t kMaximumCachedDocuments = 64;
  /// Bytes all cached glyph documents of one host document may retain together. The newest
  /// document is always kept, so the total can exceed this by one document's own bound.
  static constexpr std::size_t kMaximumCachedRetainedBytes = 64 * 1024 * 1024;
  /// Resolutions one host document remembers. Forgetting one only repeats bounded work.
  static constexpr std::size_t kMaximumCachedResolutions = 4096;
  /// Width or height of one rendered glyph image, in device pixels. No larger than the texture
  /// size every supported GPU device guarantees, so both backends accept the same glyphs.
  static constexpr int kMaximumRasterDimension = 8192;
};

/// Backend-native rendered payload for one OpenType SVG color glyph.
struct PreparedOpenTypeSvgGlyph {
  RendererImage image;  ///< CPU pixels on software, a texture on GPU. Empty without ink.
  Box2d targetRect;     ///< Unplaced text-local rectangle the image covers, baseline at y = 0.
  bool hasInk = true;   ///< False when the glyph element draws nothing for this host paint.
};

/**
 * Resolve one glyph's SVG document: decode, parse, isolate the glyph element and bound its ink.
 *
 * The result is a function of the font bytes alone and is remembered on \p hostRegistry. The
 * resolver this library registers for the text layer (\ref OpenTypeSvgGlyphResolverFn) returns
 * the same result, reusing the document the text layer already located.
 *
 * The document is parsed by the strict SVG parser in secure-static mode with no resource loader
 * and its own fixed resource budget, within \ref OpenTypeSvgGlyphLimits. A document is ineligible
 * when it is malformed or over a bound, has no element for the glyph, contains an element the
 * OpenType SVG profile forbids or an `image` element, or holds ink the measurement cannot bound:
 * a filter, marker geometry, a stroke that does not scale with its geometry, clip geometry past
 * the limits drawing accepts, or more content than one scan may reach. Nothing is ever removed from
 * a document to make it eligible.
 *
 * @param hostRegistry Registry of the document that owns the text.
 * @param fontManager Font source.
 * @param font Font containing the glyph.
 * @param glyphIndex Glyph identifier.
 */
[[nodiscard]] OpenTypeSvgGlyphResolution ResolveOpenTypeSvgGlyphDocument(
    Registry& hostRegistry, const FontManager& fontManager, FontHandle font, int glyphIndex);

/// What one host document's glyph caches hold.
struct OpenTypeSvgGlyphCacheUsage {
  std::size_t documents = 0;      ///< Parsed glyph documents kept for drawing.
  std::size_t retainedBytes = 0;  ///< Bytes those documents retain together.
  std::size_t resolutions = 0;    ///< Remembered resolutions.
};

/// Report what \p hostRegistry's glyph caches hold, for tests that pin their bounds.
[[nodiscard]] OpenTypeSvgGlyphCacheUsage OpenTypeSvgGlyphCacheUsageForTesting(
    Registry& hostRegistry);

/// Run \p work as if this thread were already resolving or drawing a glyph document, for tests
/// of the guard that refuses nested glyph-document work.
void RunInsideOpenTypeSvgGlyphDocumentForTesting(const std::function<void()>& work);

/// Prepared SVG glyphs of one text root, chosen under the text root's deterministic work caps.
class OpenTypeSvgGlyphTextCache {
public:
  /// @param sharedSelector Selection of the whole text root to use instead of a selector of this
  ///     cache's own, or null. Shared ownership keeps it alive for the draw.
  explicit OpenTypeSvgGlyphTextCache(std::shared_ptr<OpenTypeSvgGlyphSelector> sharedSelector = {})
      : sharedSelector_(std::move(sharedSelector)) {}

  /// Return a prepared glyph, or null when the glyph is not drawn from an SVG document.
  /// @param renderer Host renderer.
  /// @param hostRegistry Text document registry.
  /// @param fontManager Font source.
  /// @param font Font containing the glyph.
  /// @param glyphIndex Glyph identifier.
  /// @param pixelEmSize Requested size of one em.
  /// @param deviceFromGlyph Placement in device pixels.
  /// @param contextPaint Host fill, stroke, and current color.
  /// @param textBudget Aggregate text budget.
  /// @param shouldCancel Predicate borrowed for this preparation only.
  std::shared_ptr<const PreparedOpenTypeSvgGlyph> prepare(
      RendererInterface& renderer, Registry& hostRegistry, const FontManager& fontManager,
      FontHandle font, int glyphIndex, double pixelEmSize, const Transform2d& deviceFromGlyph,
      const OpenTypeSvgGlyphContextPaint& contextPaint,
      RendererTextMaterializationBudget& textBudget, const std::function<bool()>& shouldCancel);

private:
  using Key = std::tuple<std::uint32_t, int, double, double, double, double, double, std::uint32_t,
                         std::uint64_t, std::uint64_t>;
  OpenTypeSvgGlyphSelector ownSelector_;
  std::shared_ptr<OpenTypeSvgGlyphSelector> sharedSelector_;
  std::map<Key, std::shared_ptr<const PreparedOpenTypeSvgGlyph>> entries_;
};

/**
 * Render one eligible OpenType SVG glyph through a backend-matched offscreen renderer.
 *
 * Eligibility and ink bounds come from \ref ResolveOpenTypeSvgGlyphDocument, so this never
 * decides anything a geometry query could observe. GPU hosts return only a texture snapshot; they
 * never read pixels back.
 *
 * The glyph root inherits supported solid host fill and stroke paints through the required
 * user-agent rules. Paint-server references use their solid fallback or no paint. Context opacity
 * and context-value stroke metrics are not yet represented by Donner's property value types.
 *
 * @param renderer Host renderer whose backend and budgets the offscreen renderer inherits.
 * @param hostRegistry Registry of the text document and parsed-document cache.
 * @param fontManager Font source.
 * @param font Font containing the glyph.
 * @param glyphIndex Glyph identifier.
 * @param pixelEmSize Requested size of one em in text-local pixels.
 * @param deviceFromGlyph Complete transform from unplaced glyph-local pixels to device pixels.
 * @param contextPaint Host fill, stroke, and current color inherited by the glyph document.
 * @param textBudget Aggregate text resource budget for this frame.
 * @param shouldCancel Optional cancellation predicate polled while the glyph is drawn.
 * @return Prepared payload, or no value when the glyph is ineligible, the frame budget refuses
 *     it, or the draw was cancelled.
 */
[[nodiscard]] std::optional<PreparedOpenTypeSvgGlyph> PrepareOpenTypeSvgGlyph(
    RendererInterface& renderer, Registry& hostRegistry, const FontManager& fontManager,
    FontHandle font, int glyphIndex, double pixelEmSize, const Transform2d& deviceFromGlyph,
    const OpenTypeSvgGlyphContextPaint& contextPaint, RendererTextMaterializationBudget& textBudget,
    const std::function<bool()>& shouldCancel = {});

/**
 * Composite a prepared SVG glyph using the shaped glyph's placement transform.
 *
 * @param renderer Active host renderer.
 * @param glyph Prepared backend-native image.
 * @param localFromGlyph Transform from the unplaced glyph em square to text-local space.
 * @param opacity Text-span opacity.
 * @return True when the glyph was drawn or has no ink; false when the payload could not be drawn.
 */
[[nodiscard]] bool DrawPreparedOpenTypeSvgGlyph(RendererInterface& renderer,
                                                const PreparedOpenTypeSvgGlyph& glyph,
                                                const Transform2d& localFromGlyph, double opacity);

/// Placement of an SVG glyph's already-scaled em square into text-local space.
/// @param glyph Shaped glyph carrying stretch, rotation and baseline position.
/// @return Transform applying stretch, rotation and then translation.
[[nodiscard]] Transform2d OpenTypeSvgGlyphPlacementTransform(const TextGlyph& glyph);

}  // namespace donner::svg
