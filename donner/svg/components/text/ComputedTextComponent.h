#pragma once
/// @file

#include <algorithm>
#include <array>
#include <bitset>
#include <entt/entity/entity.hpp>  // entt::entity, entt::null
#include <memory>
#include <optional>
#include <span>
#include <unordered_map>
#include <variant>
#include <vector>

#include "donner/base/Length.h"
#include "donner/base/Path.h"
#include "donner/base/RcString.h"
#include "donner/base/SmallVector.h"
#include "donner/base/Utils.h"
#include "donner/css/Color.h"
#include "donner/svg/components/RenderingInstanceComponent.h"
#include "donner/svg/components/text/TextPathComponent.h"
#include "donner/svg/core/DominantBaseline.h"
#include "donner/svg/core/FontKerning.h"
#include "donner/svg/core/FontStretch.h"
#include "donner/svg/core/FontStyle.h"
#include "donner/svg/core/FontSynthesisSmallCaps.h"
#include "donner/svg/core/FontSynthesisStyle.h"
#include "donner/svg/core/FontVariant.h"
#include "donner/svg/core/FontVariationSettings.h"
#include "donner/svg/core/LengthAdjust.h"
#include "donner/svg/core/OverflowWrap.h"
#include "donner/svg/core/PaintOrder.h"
#include "donner/svg/core/Stroke.h"
#include "donner/svg/core/TextAnchor.h"
#include "donner/svg/core/TextDecoration.h"
#include "donner/svg/core/TextOrientation.h"
#include "donner/svg/core/TextTransform.h"
#include "donner/svg/core/UnicodeBidi.h"
#include "donner/svg/core/Visibility.h"
#include "donner/svg/core/WhiteSpace.h"
#include "donner/svg/properties/PropertyRegistry.h"
#include "donner/svg/text/TextTypes.h"

namespace donner::svg {
struct SnapshotFontPayload;
}

namespace donner::svg::components {

/// One originating text-decoration declaration, independent of descendant declarations.
struct TextDecorationOrigin {
  TextDecoration lines = TextDecoration::None;       ///< Lines contributed by this origin.
  ResolvedPaintServer fill = PaintServer::None();    ///< Origin's resolved fill.
  ResolvedPaintServer stroke = PaintServer::None();  ///< Origin's resolved stroke.
  double fillOpacity = 1.0;                          ///< Origin's fill opacity.
  double strokeOpacity = 1.0;                        ///< Origin's stroke opacity.
  std::optional<ResolvedTextFont> font;              ///< Origin's resolved face and used size.
  std::shared_ptr<const SnapshotFontPayload> snapshotFont;  ///< Snapshot-owned font bytes.
  double strokeWidth = 0.0;                                 ///< Origin's resolved SVG stroke width.
  PaintOrder paintOrder;  ///< Origin's `paint-order`, which orders the decoration's fill/stroke.
  TextDecorationStyle style = TextDecorationStyle::Solid;  ///< Declaring element's line style.
  TextDecorationThickness thickness;  ///< Explicit dimensions are resolved to pixels.
  /// Staged span pattern slot for this origin's fill, or nullopt when it uses the element's own
  /// pattern or has no pattern fill.
  std::optional<std::uint64_t> fillPatternSlot;
  /// Staged span pattern slot for this origin's stroke, or nullopt when it uses the element's own
  /// pattern or has no pattern stroke.
  std::optional<std::uint64_t> strokePatternSlot;

  /// Whether prepared paint names \p originPaint's resource in the same coordinate context.
  /// @param originPaint This origin's resolved fill or stroke paint.
  /// @param prepared Paint whose backend resource is available for reuse.
  static bool usesPreparedPaint(const ResolvedPaintServer& originPaint,
                                const ResolvedPaintServer& prepared) {
    const auto* origin = std::get_if<PaintResolvedReference>(&originPaint);
    const auto* candidate = std::get_if<PaintResolvedReference>(&prepared);
    if (!origin || !candidate || !origin->reference.valid() ||
        origin->reference.handle != candidate->reference.handle ||
        origin->contextRemap.has_value() != candidate->contextRemap.has_value()) {
      return false;
    }
    if (!origin->contextRemap) {
      return true;
    }
    const auto& a = *origin->contextRemap;
    const auto& b = *candidate->contextRemap;
    return a.contextBounds == b.contextBounds &&
           a.entityFromContextTransform == b.entityFromContextTransform &&
           a.resolveAtDrawTime == b.resolveAtDrawTime && a.seededFromStroke == b.seededFromStroke;
  }

  /// Whether prepared paint names this origin's fill resource in the same coordinate context.
  /// @param prepared Paint whose backend resource is available for reuse.
  bool usesPreparedFill(const ResolvedPaintServer& prepared) const {
    return usesPreparedPaint(fill, prepared);
  }

  /// Whether prepared paint names this origin's stroke resource in the same coordinate context.
  /// @param prepared Paint whose backend resource is available for reuse.
  bool usesPreparedStroke(const ResolvedPaintServer& prepared) const {
    return usesPreparedPaint(stroke, prepared);
  }
};

/// Immutable origin list with a shared document-family lifetime charge.
class TextDecorationData {
public:
  /// Bound per-span ancestry storage and stack-based copies used during snapshot remapping.
  static constexpr std::size_t kMaximumOrigins = 64;

  /// Reserve before allocation and copy an origin list; return null on refusal.
  /// @param family Shared document-family memory owner.
  /// @param origins Origin declarations to retain.
  static std::shared_ptr<const TextDecorationData> Create(
      std::shared_ptr<DocumentResourceFamilyBudget> family,
      std::span<const TextDecorationOrigin> origins) {
    if (!family || origins.empty() || origins.size() > kMaximumOrigins) {
      return nullptr;
    }
    const std::size_t bytes =
        sizeof(TextDecorationData) + origins.size() * sizeof(TextDecorationOrigin);
    if (!family->reserve(DocumentResourceFamilyBudget::Kind::Geometry, bytes)) {
      return nullptr;
    }
    return std::shared_ptr<const TextDecorationData>(
        new TextDecorationData(std::move(family), origins, bytes));
  }

  ~TextDecorationData() { family_->release(DocumentResourceFamilyBudget::Kind::Geometry, bytes_); }
  TextDecorationData(const TextDecorationData&) = delete;
  TextDecorationData& operator=(const TextDecorationData&) = delete;

  /// Borrow immutable declarations for this object's lifetime.
  std::span<const TextDecorationOrigin> origins() const UTILS_LIFETIME_BOUND {
    return {origins_.get(), count_};
  }
  /// Shared accounting owner for independently retained snapshot copies.
  std::shared_ptr<DocumentResourceFamilyBudget> family() const { return family_; }

private:
  TextDecorationData(std::shared_ptr<DocumentResourceFamilyBudget> family,
                     std::span<const TextDecorationOrigin> origins, std::size_t bytes)
      : family_(std::move(family)),
        origins_(std::make_unique<TextDecorationOrigin[]>(origins.size())),
        count_(origins.size()),
        bytes_(bytes) {
    std::copy(origins.begin(), origins.end(), origins_.get());
  }
  std::shared_ptr<DocumentResourceFamilyBudget> family_;
  std::unique_ptr<TextDecorationOrigin[]> origins_;
  std::size_t count_;
  std::size_t bytes_;
};

/**
 * Pre-computed layout information for a text subtree.
 *
 * A **ComputedTextComponent** is attached by the layout system to the root \ref xml_text element
 * after all \ref xml_text, \ref xml_tspan, and \ref xml_textPath descendants have been resolved.
 * It stores the final, absolute positions for each contiguous slice of text, allowing the renderer
 * to iterate quickly without re-evaluating attribute vectors on every frame.
 *
 * The component contains a single public field, `spans`, which is the computed list of text
 * spans.
 *
 * \note This structure is internal to the rendering pipeline and is not exposed through the
 *       public DOM API.
 */
struct ComputedTextComponent {
  /// Half-open range of indices into `spans`.
  struct OwnerSpanRange {
    size_t begin = 0;  ///< First span index.
    size_t end = 0;    ///< One past the last span index.
  };

  /**
   * A contiguous slice of text with fully resolved layout attributes.
   *
   * Offsets \c start and \c end refer to UTF-8 byte positions into the parent
   * string stored in \c text.  All coordinate and rotation values are given in
   * the user coordinate system and already include any inherited transformations
   * from ancestor \ref xml_text elements.
   */
  struct TextSpan {
    /// Back-reference to the original text for this span.
    RcString text;

    /// Byte index (inclusive) of the first code unit of the span within \c text.
    std::size_t start;
    /// Byte index (exclusive) one past the last code unit of the span within \c text.
    std::size_t end;

    /// Back-reference to the source entity (text, tspan, or textPath) that produced this span.
    /// Used by the renderer to look up ComputedStyleComponent for per-span properties
    /// (fill, opacity, font-weight, clip-path, mask, filter, baseline-shift, etc.).
    entt::entity sourceEntity = entt::null;

    /// PropertyRegistry fields explicitly overridden by `::first-line` / `::first-letter`.
    using PseudoPropertyMask = std::bitset<PropertyRegistry::numProperties()>;

    /// Snapshot of a pseudo-element's computed style when it declares `text-decoration`, kept
    /// separately for `::first-line` and `::first-letter` so the first letter preserves both
    /// decoration origins with their own paint and font metrics.
    struct PseudoDecorationStyle {
      std::shared_ptr<const PropertyRegistry> style;
      PseudoPropertyMask overrideMask;
      bool overridesFill = false;
      bool overridesStroke = false;
    };

    /// Optional computed property override for `::first-line` / `::first-letter` pseudo-elements.
    /// When set, layout and paint resolution use these properties instead of `sourceEntity`'s
    /// `ComputedStyleComponent`.
    std::shared_ptr<const PropertyRegistry> pseudoStyle;
    /// Properties in `pseudoStyle` explicitly overridden by a pseudo-element rule, used to overlay
    /// pseudo declarations onto `<use>` occurrence styles without clobbering inherited values.
    PseudoPropertyMask pseudoOverrideMask;
    /// Optional opacity declared directly on `::first-line` / `::first-letter`.
    std::optional<double> pseudoOpacity;
    /// Optional resolved `line-height` in pixels from `::first-line` / `::first-letter`.
    std::optional<double> pseudoLineHeightPx;
    /// Separate decoration origin styles for `::first-line` and `::first-letter` when declared.
    PseudoDecorationStyle firstLineDecorationStyle;
    PseudoDecorationStyle firstLetterDecorationStyle;
    /// True when a pseudo-element rule explicitly replaced this span's `fill` paint.
    bool pseudoOverridesFill = false;
    /// True when a pseudo-element rule explicitly replaced this span's `stroke` paint.
    bool pseudoOverridesStroke = false;
    /// True when this span currently carries `::first-line` pseudo-element styling.
    bool hasFirstLinePseudoStyle = false;
    /// True when this span currently carries `::first-letter` pseudo-element styling.
    bool hasFirstLetterPseudoStyle = false;
    /// True when `inline-size` wrapping placed this span at the start of line 2+ after trimming
    /// `::first-line` styling, so subsequent layout preserves that break instead of pulling
    /// unstyled text back onto the first line.
    bool forceWrapBreakBefore = false;

    /// The text content element whose rendering instance paints this span, or `entt::null` when
    /// the text root's own instance paints it. Set when an ancestor-or-self span declares
    /// `clip-path`, `mask`, or `filter` and therefore renders in its own layer.
    entt::entity effectOwner = entt::null;

    /// True when this span starts a new text chunk (has explicit x or y positioning).
    /// A new chunk resets the current text position and suppresses cross-span kerning.
    bool startsNewChunk = false;

    /// True when this span's source element has `display:none`. Hidden spans consume
    /// per-character attribute indices (rotate, x, y) but are not rendered and do not
    /// advance the pen position.
    bool hidden = false;

    /// Resolved fill paint for this span (solid color, gradient reference, or none).
    /// Populated by RendererDriver from sourceEntity's ComputedStyleComponent.
    ResolvedPaintServer resolvedFill;

    /// Resolved stroke paint for this span (solid color, gradient reference, or none).
    /// Populated by RendererDriver from sourceEntity's ComputedStyleComponent.
    ResolvedPaintServer resolvedStroke;

    /// Resolved CSS `color` used by currentColor and OpenType SVG context paint.
    css::RGBA currentColor = css::RGBA::RGB(0, 0, 0);

    /// True when \ref resolvedFill and \ref resolvedStroke hold the span's computed paint, so a
    /// fill of none means the span is not filled. A span whose paint was not resolved from a
    /// computed style is filled with the text element's fill.
    bool hasComputedPaint = false;

    /// True when this span's own fill decides how its glyphs are filled, rather than the text
    /// element's fill.
    [[nodiscard]] bool ownsFill() const {
      return hasComputedPaint || !std::holds_alternative<PaintServer::None>(resolvedFill);
    }

    /// The span pattern slot whose tile this span's own fill paints with, when its fill references
    /// a pattern other than the text element's own (see \ref SpanPatternPaint). Set by
    /// RendererDriver; unset when the span paints the text element's pattern, or none.
    std::optional<std::uint64_t> fillPatternSlot;

    /// @see fillPatternSlot, for the span's stroke.
    std::optional<std::uint64_t> strokePatternSlot;

    /// CSS `fill-opacity` value for this span (0.0-1.0).
    double fillOpacity = 1.0;

    /// CSS `stroke-opacity` value for this span (0.0-1.0).
    double strokeOpacity = 1.0;

    /// Stroke width in user units for this span.
    double strokeWidth = 0.0;

    /// Stroke line cap used for text outlines in this span.
    StrokeLinecap strokeLinecap = StrokeLinecap::Butt;

    /// Stroke line join used for text outlines in this span.
    StrokeLinejoin strokeLinejoin = StrokeLinejoin::Miter;

    /// Stroke miter limit used for text outlines in this span.
    double strokeMiterLimit = 4.0;

    /// Stroke dash lengths in user units for this span (`stroke-dasharray`), shared by every span
    /// styled by the same element so a text of many chunks holds one copy; null for a solid
    /// stroke.
    std::shared_ptr<const std::vector<double>> strokeDashArray;

    /// Stroke dash offset in user units for this span (`stroke-dashoffset`).
    double strokeDashOffset = 0.0;

    /// The span's stroke dash lengths in user units; empty for a solid stroke. The view borrows the
    /// dash list this span holds, so it is valid only while this span, or another span sharing the
    /// same list, keeps it.
    [[nodiscard]] std::span<const double> strokeDashLengths() const UTILS_LIFETIME_BOUND {
      return strokeDashArray ? std::span<const double>(*strokeDashArray)
                             : std::span<const double>();
    }

    /// CSS font-weight for this span (100-900, 400=normal, 700=bold).
    /// Populated by RendererDriver from sourceEntity.
    int fontWeight = 400;

    /// CSS font-style for this span (normal/italic/oblique).
    /// Populated by RendererDriver from sourceEntity.
    FontStyle fontStyle = FontStyle::Normal;

    /// CSS font-stretch for this span (condensed/normal/expanded).
    /// Populated by RendererDriver from sourceEntity.
    FontStretch fontStretch = FontStretch::Normal;

    /// Whether used font size automatically supplies the OpenType `opsz` axis.
    bool fontOpticalSizing = true;

    /// Explicit low-level OpenType variation coordinates inherited from computed style.
    FontVariationSettings fontVariationSettings;

    /// CSS font-variant for this span (normal/small-caps).
    /// Populated by RendererDriver from sourceEntity.
    FontVariant fontVariant = FontVariant::Normal;

    /// Resolved policy for synthesizing small caps when the drawing face lacks them.
    FontSynthesisSmallCaps fontSynthesisSmallCaps = FontSynthesisSmallCaps::Auto;
    /// Preferred OpenType language systems resolved from the inherited XML language.
    std::array<uint32_t, 3> openTypeLanguageTags{};

    /// Resolved kerning policy; absent values use the text root layout parameters.
    std::optional<FontKerning> fontKerning;

    /// Resolved size adjustment; an absent outer value uses root parameters, while an empty
    /// inner value explicitly disables adjustment (`font-size-adjust: none`).
    std::optional<std::optional<double>> fontSizeAdjust;

    /// CSS font-size for this span. When different from the text element's font-size,
    /// the layout engine uses this to shape glyphs at the correct size.
    /// Populated by RendererDriver from sourceEntity.
    Lengthd fontSize;
    /// True when computed style supplied fontSize, including an explicit zero. Unresolved
    /// programmatic spans keep their root-size fallback when fontSize has the default zero value.
    bool hasResolvedFontSize = false;

    /// Per-element font and line metrics used to resolve this span's authored lengths. Retained so
    /// renderer and geometry-query layouts use the same context for positions, spacing, and
    /// baseline shifts.
    std::shared_ptr<const FontMetrics> fontMetrics;

    /// CSS font-family list for this span, shared by every span styled by the same element, so a
    /// text of many spans holds one copy; null until resolved.
    std::shared_ptr<const SmallVector<RcString, 1>> fontFamilies;

    /// The span's font-family list; empty until resolved. The view borrows the list this span
    /// holds, so it is valid only while this span, or another span sharing the list, keeps it.
    [[nodiscard]] std::span<const RcString> fontFamilyList() const UTILS_LIFETIME_BOUND {
      return fontFamilies ? std::span<const RcString>(fontFamilies->data(), fontFamilies->size())
                          : std::span<const RcString>();
    }

    /// Sets the span's font-family list to its own copy of \p families.
    void setFontFamilies(SmallVector<RcString, 1> families) {
      fontFamilies = std::make_shared<const SmallVector<RcString, 1>>(std::move(families));
    }

    /// Indicates whether baseline-shift was set via the `sub` or `super` keywords,
    /// which should be resolved from font OS/2 metrics at layout time.
    enum class BaselineShiftKeyword : uint8_t { Length, Sub, Super };

    /// CSS `baseline-shift` value for this span. For `Length` keyword, this is the explicit
    /// shift value. For `Sub`/`Super`, this is a fallback em-based value; layout engines
    /// should prefer font OS/2 metrics when available.
    Lengthd baselineShift;

    /// Whether baseline-shift was `sub`, `super`, or an explicit length/percentage.
    BaselineShiftKeyword baselineShiftKeyword = BaselineShiftKeyword::Length;

    /// Unresolved baseline-shift values from ancestor tspan elements. Each entry is the ancestor's
    /// (baseline-shift keyword, baseline-shift Lengthd, font metrics). Layout engines
    /// resolve each entry using font OS/2 metrics for sub/super or toPixels() for explicit lengths,
    /// then sum to get the total ancestor shift.
    struct AncestorShift {
      BaselineShiftKeyword keyword;
      Lengthd shift;
      std::shared_ptr<const FontMetrics> fontMetrics;
    };
    /// Ordered stack of baseline shifts contributed by ancestor text spans.
    SmallVector<AncestorShift, 2> ancestorBaselineShifts;

    /// Effective baseline alignment for this span: the CSS `alignment-baseline` value when not
    /// Auto, otherwise the span's resolved (inherited) `dominant-baseline`. Auto means the
    /// alphabetic baseline (no shift). Populated by RendererDriver from sourceEntity.
    DominantBaseline alignmentBaseline = DominantBaseline::Auto;

    /// Computed glyph orientation for vertical text.
    TextOrientation textOrientation = TextOrientation::Mixed;

    /// CSS `visibility` value for this span. Hidden/collapsed spans are laid out normally
    /// (they still advance the pen position) but their glyphs are not drawn.
    /// Populated by RendererDriver from sourceEntity.
    Visibility visibility = Visibility::Visible;

    /// Product of the CSS `opacity` of every text content element from \ref sourceEntity up to,
    /// but excluding, the element whose rendering instance paints this span - the text root, or
    /// \ref effectOwner when set. That element applies its own `opacity` through its isolated
    /// layer, so counting it here would apply it twice. Populated by RendererDriver.
    double opacity = 1.0;

    /// CSS `letter-spacing` for this span, resolved to pixels. Populated by RendererDriver.
    double letterSpacingPx = 0.0;
    /// CSS `word-spacing` for this span, resolved to pixels. Populated by RendererDriver.
    double wordSpacingPx = 0.0;

    /// Per-span text-decoration bitmask, inherited from the declaring ancestor.
    TextDecoration textDecoration = TextDecoration::None;

    /// CSS `paint-order` for this span. Controls whether fill or stroke is painted first
    /// (markers do not apply to text). Populated by RendererDriver from sourceEntity.
    PaintOrder paintOrder;

    /// All originating decoration declarations affecting this span, outermost first.
    std::shared_ptr<const TextDecorationData> decorations;

    /// Per-span text-anchor value. Used for per-chunk text-anchor adjustment:
    /// each text chunk uses the text-anchor of its first rendered character's element.
    /// Populated by RendererDriver from sourceEntity's ComputedStyleComponent.
    TextAnchor textAnchor = TextAnchor::Start;
    /// Whether this span's inline progression runs right to left: `direction: rtl` on a
    /// horizontal line that is not on a path. Its chunks anchor from their right edge, and the
    /// current text position after them is their left edge.
    bool rightToLeftInline = false;

    /// An element whose `unicode-bidi` places bidi controls around its content.
    struct BidiEmbedding {
      entt::entity element = entt::null;              ///< Element enclosing the span.
      UnicodeBidi unicodeBidi = UnicodeBidi::Normal;  ///< The element's `unicode-bidi`.
      bool rightToLeft = false;                       ///< Whether its `direction` is `rtl`.
    };
    /// Elements between the text root and this span, the span's own element included, whose
    /// `unicode-bidi` is not `normal`, outermost first. The text root's own value applies to its
    /// whole paragraph instead.
    SmallVector<BidiEmbedding, 1> bidiEmbeddings;

    /// Whitespace policy resolved when source text is normalized.
    WhiteSpace whiteSpace = WhiteSpace::Normal;
    /// Whether normalization preserved space characters, including legacy xml:space.
    bool preservesSpaces = false;
    /// Presentation-only transformation resolved from this span's computed style.
    TextTransform textTransform = TextTransform::None;
    /// Common ancestor's whitespace policy at the boundary with the next nonempty span.
    std::optional<WhiteSpace> boundaryWhiteSpace;

    /// Per-span textLength override from the source element's TextComponent.
    /// When set, textLength adjustment is applied to this span's run individually
    /// rather than using the global textLength from TextParams.
    std::optional<Lengthd> textLength;
    /// Per-span lengthAdjust from the source element's TextComponent.
    LengthAdjust lengthAdjust = LengthAdjust::Default;

    /// Per-character absolute X positions from \c x attribute lists. Indexed by character
    /// (codepoint) index within the span. \c nullopt means no explicit position - the glyph
    /// advances naturally from the previous character. Index 0 holds the span-start position.
    SmallVector<std::optional<Lengthd>, 1> xList;
    /// Per-character absolute Y positions from \c y attribute lists.
    SmallVector<std::optional<Lengthd>, 1> yList;
    /// Per-character relative X offsets from \c dx attribute lists.
    SmallVector<std::optional<Lengthd>, 1> dxList;
    /// Per-character relative Y offsets from \c dy attribute lists.
    SmallVector<std::optional<Lengthd>, 1> dyList;
    /// Declaring element of each authored position, aligned with the corresponding list.
    SmallVector<Entity, 1> xListOwners;
    SmallVector<Entity, 1> yListOwners;
    SmallVector<Entity, 1> dxListOwners;
    SmallVector<Entity, 1> dyListOwners;
    /// Per-character rotation in degrees from \c rotate attribute lists. Per SVG spec, the
    /// last value repeats for all subsequent characters beyond the list length.
    SmallVector<double, 1> rotateList;

    /// Returns true if xList[0] has an explicit value.
    bool hasExplicitX() const { return !xList.empty() && xList[0].has_value(); }
    /// Returns true if yList[0] has an explicit value.
    bool hasExplicitY() const { return !yList.empty() && yList[0].has_value(); }

    /// If set, glyphs in this span are positioned along this path (for \ref xml_textPath).
    std::optional<Path> pathSpline;
    /// The \ref xml_textPath entity that supplied \ref pathSpline, if any.
    entt::entity textPathSourceEntity = entt::null;
    /// Start offset along the path (resolved to pixels).
    double pathStartOffset = 0.0;
    /// How glyphs are placed along \ref pathSpline.
    TextPathMethod textPathMethod = TextPathMethod::Align;
    /// True when a \ref xml_textPath element's href could not be resolved. Per SVG spec,
    /// a textPath with an invalid or missing href does not render.
    bool textPathFailed = false;
    /// Resolved permission to synthesize an oblique face for this span.
    FontSynthesisStyle fontSynthesisStyle = FontSynthesisStyle::Auto;
    /// Emergency breaking policy from this span's computed style.
    OverflowWrap overflowWrap = OverflowWrap::Normal;
  };

  // Computed spans with positioning data for rendering.
  SmallVector<TextSpan, 1> spans;
  /// True when some span holds a \ref TextSpan::fillPatternSlot or \ref
  /// TextSpan::strokePatternSlot, so a draw that stages no span pattern has to clear them.
  bool spanPatternSlotsAssigned = false;
  /// One occurrence-resolved font size per authored text owner.
  std::unordered_map<entt::entity, Lengthd> textLengthOwnerFontSizes;
  /// Metrics of each authored textLength declaration owner, shared with spans of the same style.
  std::unordered_map<entt::entity, std::shared_ptr<const FontMetrics>> textLengthOwnerFontMetrics;
  /// Contiguous computed-span range covered by each authored text owner.
  std::unordered_map<entt::entity, OwnerSpanRange> ownerSpanRanges;
  /// Ancestor positioning-list probes made while building \ref spans. Diagnostic, not a stable
  /// API: the count stays proportional to the characters plus the ancestors of each span.
  std::size_t positioningListProbes = 0;
  /// Ancestor steps taken while resolving \ref TextSpan::boundaryWhiteSpace. Diagnostic, not a
  /// stable API: the count stays proportional to the ancestors of each adjacent span pair.
  std::size_t boundaryAncestorSteps = 0;
  /// True when `::first-line` styling was applied before `inline-size` soft wrapping and must
  /// be trimmed to the first formatted line once layout computes wrap breaks.
  bool needsWrappedFirstLineTrim = false;
};

/// Overlays only the properties marked in \p overrideMask from \p pseudoStyle onto \p occurrence.
inline PropertyRegistry MergePseudoStyleIntoOccurrence(
    const PropertyRegistry& occurrence, const PropertyRegistry& pseudoStyle,
    const ComputedTextComponent::TextSpan::PseudoPropertyMask& overrideMask) {
  PropertyRegistry merged = occurrence;
  const auto srcTuple = pseudoStyle.allProperties();
  auto dstTuple = merged.allPropertiesMutable();
  PropertyRegistry::forEachProperty<0, PropertyRegistry::numProperties()>([&](auto index) {
    if (overrideMask.test(index.value)) {
      std::get<index.value>(dstTuple) = std::get<index.value>(srcTuple);
    }
  });
  return merged;
}

/// Resolves the effective PropertyRegistry for a span that may carry pseudo-element overrides.
/// When \p styleEntity differs from \p span.sourceEntity (e.g. a `<use>` occurrence), overlays
/// only the properties marked in \p span.pseudoOverrideMask onto \p occurrenceProperties;
/// otherwise returns \p span.pseudoStyle directly without copying.
inline const PropertyRegistry* ResolveEffectiveSpanProperties(
    const ComputedTextComponent::TextSpan& span, entt::entity styleEntity,
    const PropertyRegistry* occurrenceProperties, std::optional<PropertyRegistry>& mergedStorage) {
  if (!span.pseudoStyle) {
    return occurrenceProperties;
  }
  if (styleEntity != span.sourceEntity && occurrenceProperties != nullptr) {
    mergedStorage.emplace(MergePseudoStyleIntoOccurrence(*occurrenceProperties, *span.pseudoStyle,
                                                         span.pseudoOverrideMask));
    return &*mergedStorage;
  }
  return span.pseudoStyle.get();
}

}  // namespace donner::svg::components
