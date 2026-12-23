#pragma once
/// @file

#include <entt/entity/entity.hpp>  // entt::entity, entt::null
#include <optional>
#include <unordered_map>
#include <vector>

#include "donner/base/Box.h"
#include "donner/base/Path.h"
#include "donner/base/Vector2.h"
#include "donner/svg/resources/FontCatalogTypes.h"
#include "donner/svg/text/TextTypes.h"

namespace donner::svg::components {

/**
 * Cached geometry for text layout and text-derived public API queries.
 *
 * Attached to the root `<text>` entity and populated from the shared text engine. This stores
 * per-glyph outlines and per-character metrics so DOM APIs can answer geometry queries without
 * duplicating text layout logic.
 */
struct ComputedTextGeometryComponent {
  /// Faces used to compute these runs, including pending fallback resolutions. A second root
  /// keeps its own dependency even when the manager reused an existing face lookup.
  std::vector<FontFaceDependency> fontDependencies;
  uint64_t fontResourceRevision = 0;  ///< Font resolution revision used for this geometry.
  /// \ref FontManager::hostFontKey when this was prepared; a different key makes it stale.
  uint64_t hostFontKey = 0;
  uint64_t bitmapGlyphDecodeRevision = 0;  ///< Observed bitmap decode outcomes used by geometry.
  bool retryAfterTextPathWorkRejection = false;  ///< Retry in a fresh preparation/query epoch.
  /**
   * Outline geometry for a single rendered glyph.
   */
  struct GlyphGeometry {
    entt::entity sourceEntity = entt::null;  ///< Span source entity that owns this glyph.
    Path path;                               ///< Glyph outline in text-element local coordinates.
    Box2d extent;                            ///< Ink bounds in text-element local coordinates.
    /// Index of the layout run (one per text span) that placed this glyph.
    std::size_t run = 0;
    /// Whether a text chunk starts with this glyph within its run: a glyph since the run's
    /// previous outline, this one included, starts a chunk, and the run has an earlier outline.
    /// The renderer strokes each chunk of a run as one shape.
    bool startsTextChunk = false;
  };

  /**
   * Cached geometry for one addressable character.
   */
  struct CharacterGeometry {
    entt::entity sourceEntity = entt::null;     ///< Source entity that owns this character.
    Vector2d startPosition = Vector2d::Zero();  ///< Character start position in local coords.
    Vector2d endPosition = Vector2d::Zero();    ///< Character end position in local coords.
    Box2d extent = Box2d();                     ///< Character ink bounds in local coords.
    double rotation = 0.0;                      ///< Rotation in degrees.
    double advance = 0.0;                       ///< Advance magnitude.
    bool rendered = false;                      ///< True if a logical positioned record exists.
    bool hasExtent = false;                     ///< True if extent contains real glyph bounds.
  };

  std::vector<GlyphGeometry> glyphs;  ///< Cached glyph outlines for the text root.
  /// An intrinsic image blocks conversion to painted outlines. Its original glyph may still
  /// have a scalable contour for a clip path. Retain its location, avoiding a second outline
  /// decode and storage for ordinary painted text.
  struct IntrinsicGlyph {
    entt::entity sourceEntity = entt::null;  ///< Text span owning this occurrence.
    std::size_t run = 0;                     ///< Index in runs.
    std::size_t index = 0;                   ///< Glyph index within that run.
    /// Text-local ink bounds when the host supplies a stroke for an OpenType SVG glyph.
    std::optional<Box2d> strokedExtent;
  };
  std::vector<IntrinsicGlyph> intrinsicGlyphs;  ///< Non-outline painting occurrences.
  std::vector<CharacterGeometry> characters;    ///< Cached character metrics in logical order.
  std::vector<TextRun> runs;                    ///< Cached layout runs for renderer reuse.
  Box2d inkBounds;                              ///< Union of glyph ink bounds.
  Box2d emBoxBounds;                            ///< Union of em-box bounds used for text bbox.
  double usedFontSizePx = 0.0;                  ///< Root run's occurrence-resolved font size.
  double lineHeightPx = 0.0;                    ///< Root run's occurrence-resolved line advance.
  double ascentPx = 0.0;                        ///< Root run ascent above its baseline.
  double descentPx = 0.0;                       ///< Root run descent below its baseline.
  std::unordered_map<entt::entity, Box2d> objectBoundsByEntity;
  ///< Glyph-cell bounds by text content entity subtree, built once per text root.
};

}  // namespace donner::svg::components
