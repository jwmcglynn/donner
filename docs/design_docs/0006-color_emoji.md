# Color Emoji Support

**Status:** Implemented

CBDT/CBLC color bitmap emoji rendering ships in the `text_full` tier: `FontManager` accepts
bitmap-only fonts and `TextBackendFull` extracts BGRA bitmaps through FreeType. Both text tiers also
decode a bounded subset of trusted OpenType `sbix` tables: PNG strikes and bounded `dupe` chains.
`RendererTinySkia` and `RendererGeode` place these resources in glyph and `paint-order`, scale them
through the image path, and use a scalable outline instead when a bitmap cannot be placed on a
stretched text path. Subject to each tier's normal font trust policy, both tiers also render bounded
OpenType SVG glyph documents through a secure-static child document and backend-matched offscreen;
Geode retains the result as a texture. COLR/CPAL remains unimplemented in this design state.
See [text/0052-3-rtl_and_complex_scripts.md](text/0052-3-rtl_and_complex_scripts.md#color-emoji) for the
current implementation summary and test coverage; the rest of this document is the original design
proposal, kept for rationale (git history has the full text if this summary is later trimmed).

## Overview

Enable rendering of color emoji in SVG `<text>` elements, targeting fonts that use the CBDT/CBLC (Color Bitmap Data Table) format, such as Noto Color Emoji.

## Current Implementation

- `FontManager` retains accepted bitmap-only faces for the full backend and validated trusted sfnt
  tables for both backends.
- `TextBackendFull` extracts CBDT/CBLC strikes through `FT_LOAD_COLOR`. Both backends use
  `SbixGlyph` for trusted `sbix` PNG records and bounded `dupe` resolution.
- The `sbix` reader rejects overlay mode, JPEG and other unsupported graphic types, malformed or
  oversized tables/images, duplicate cycles and chains deeper than its bound. Rejection falls back
  to a scalable outline when the face supplies one; otherwise the glyph contributes no bitmap.
- Text inside a `clipPath` clips with the scalable contour of a glyph that paints a bitmap.
- `tech(color-sbix)` remains parse-only. The font format working does not yet make CSS source
  technology hints select or skip a source.
- `OpenTypeSvgGlyph` admits version-0 SVG tables with bounded ordered records and plain or gzip
  documents of at most 1 MiB encoded and decoded. Secure-static parsing with no resource loader
  preserves internal styles and references and propagates supported solid `context-fill`,
  `context-stroke` and `currentColor` values.
- Whether a glyph is drawn from its SVG document is resolved once, before any draw, as a function
  of the font bytes alone: the document must parse within 4,096 elements and 64 levels under its
  own fixed resource budget, contain no element the OpenType SVG profile forbids and no `image`,
  and have ink that can be bounded without rendering (no filter, marker or non-scaling stroke).
  Text geometry, ink bounds, outline conversion and both renderers share that resolution, so none
  of them changes after a first draw. Each text element resolves at most 256 distinct glyph
  documents and 8 MiB of document bytes; later glyphs keep their bitmap or outline.
- A glyph whose root does not carry its `glyphN` id is drawn as a reference to its own element,
  so the rest of a shared document stays available to it and is not drawn.
- Both renderers prefer an eligible SVG glyph over sbix/CBDT and the scalable outline. An absent or
  ineligible document falls through without suppressing the next representation. Stretched text
  paths use the scalable outline because the prepared image cannot follow a warped glyph.

## Font Format Landscape

Color emoji fonts use one of four table formats:

| Format | Data Type | Used By | Donner support |
|--------|-----------|---------|-----------------|
| **CBDT/CBLC** | Embedded PNG bitmaps | Noto Color Emoji, older Android | Full tier through FreeType |
| **sbix** | Embedded bitmap strikes and duplicate records | Apple-platform color fonts | Shared bounded PNG decoder |
| **COLR/CPAL** v0 | Layered color vector glyphs | Windows emoji, Twemoji | Not implemented here |
| **COLR** v1 | Gradient/transform-extended vectors | Google Fonts (newer) | Not implemented here |
| **SVG** table | Embedded SVG documents per glyph | Firefox emoji, Adobe fonts | Shared bounded secure-static renderer |

The original implementation targeted CBDT/CBLC. The shipped follow-through adds the bounded
trusted `sbix` subset and bounded OpenType SVG glyph documents described above; COLR remains
separate work.

## Design

### Original Scope: text-full CBDT/CBLC

CBDT/CBLC extraction requires FreeType and stays gated behind `DONNER_TEXT_FULL`. The simple tier
does not decode CBDT/CBLC, but it does share the trusted `sbix` PNG path.

The architecture below records the original CBDT proposal. Current interfaces are documented by
`TextBackend.h` and [0010-text_rendering.md](0010-text_rendering.md).

### Architecture Changes

#### 1. FontManager: Accept bitmap-only fonts

When `stbtt_InitFont` fails, check if the font has a valid `head` table (minimal TrueType validity). If so, store the font data and return a valid `FontHandle`, but leave `stbtt_fontinfo` uninitialized.

```cpp
struct LoadedFont {
  // ... existing fields ...
  bool bitmapOnly = false;  // True if stbtt_InitFont failed (CBDT/COLR font).
};
```

- `fontInfo()` returns `nullptr` for bitmap-only fonts (no stb_truetype access).
- `fontData()` still works — returns raw bytes for FreeType/HarfBuzz.
- `scaleForPixelHeight()` reads `head.unitsPerEm` directly for bitmap-only fonts.

#### 2. TextShaper: Bitmap glyph extraction

Add a new method alongside `glyphOutline`:

```cpp
struct BitmapGlyph {
  std::vector<uint8_t> pngData;  // Raw PNG image data.
  int width = 0;
  int height = 0;
  double bearingX = 0;  // Horizontal offset from glyph origin.
  double bearingY = 0;  // Vertical offset from baseline (positive = up).
  double ppem = 0;      // Pixels-per-em the bitmap was designed for.
};

std::optional<BitmapGlyph> TextShaper::bitmapGlyph(FontHandle font, int glyphIndex, float scale);
```

Implementation:
1. Load glyph via `FT_Load_Glyph(face, glyphIndex, FT_LOAD_COLOR)`.
2. Check `face->glyph->format == FT_GLYPH_FORMAT_BITMAP`.
3. Extract bitmap: `face->glyph->bitmap` contains raw pixel data (format `FT_PIXEL_MODE_BGRA` for CBDT).
4. The bitmap's `rows`, `width`, `pitch` give dimensions; `bitmap_left`/`bitmap_top` give bearing.
5. Return the BGRA pixel data (or the raw PNG strike data if available via `FT_Load_Glyph` with `FT_LOAD_NO_BITMAP` flag variations).

Note: FreeType's CBDT implementation decodes the PNG internally and returns BGRA pixels, not raw PNG. The bitmap size depends on the strike selected for the requested ppem.

#### 3. RendererTinySkia: Bitmap glyph rendering

In the glyph rendering loop, after attempting `glyphOutline`:

```cpp
#ifdef DONNER_TEXT_FULL
Path glyphPath = shaper.glyphOutline(run.font, glyph.glyphIndex, scale);
if (glyphPath.empty()) {
  // Try bitmap glyph (color emoji).
  if (auto bitmap = shaper.bitmapGlyph(run.font, glyph.glyphIndex, scale)) {
    // Scale the bitmap from its native ppem to the requested font size.
    // Draw as an RGBA image at the glyph position.
    drawBitmapGlyph(*bitmap, glyph, scale, currentTransform_);
    continue;
  }
}
#endif
```

The bitmap needs to be scaled from its native resolution (typically 128x128 for NotoColorEmoji) to the requested font size. This is a simple image scale + blit operation.

#### 4. Scaling

CBDT fonts contain bitmap strikes at fixed sizes (e.g., 128px for NotoColorEmoji). When rendering at a different size (e.g., 32px), the bitmap must be scaled:

- Scale factor: `requestedSize / strikePpem`
- FreeType selects the best strike automatically via `FT_Select_Size` or the default size selection.
- The renderer scales the bitmap during drawing using the existing image rendering infrastructure (tiny_skia's `drawImageRect`).

### What This Does NOT Support

- **COLR/CPAL** (layered color vectors): Requires iterating color layers via `FT_Get_Color_Glyph_Layer` and rendering each layer with its palette color. Future work.
- **OpenType SVG profile gaps**: Context opacity, context-value stroke metrics and paint-server
  context values are not represented. A document that holds a profile-forbidden element, an
  `image`, or ink that cannot be bounded without rendering is refused as a whole, where the
  profile would only hide the offending element. A group property on the root of a shared document
  does not apply to a glyph drawn through its own element. Stretched text paths use another glyph
  representation.
- **Simple-tier CBDT/CBLC**: CBDT requires FreeType. The simple tier supports only the separate
  trusted `sbix` PNG subset.
- **Emoji sequences**: ZWJ sequences (e.g., family emoji) require HarfBuzz cluster mapping, which is already handled by the shaping pipeline. The rendering change is per-glyph.

### Test Coverage

Resvg test suite tests that exercise emoji:
- `e-text-027.svg`: Four emoji with Noto Color Emoji (CBDT)
- `e-text-028.svg`: Emoji with Noto Color Emoji, font-size variation
- `e-text-029.svg`: Emoji with Noto Color Emoji, different codepoints
- `text/color-font/sbix.svg`: trusted CFF outline plus sbix PNG strike, exercised in simple, full
  and Geode lanes
- Five resvg `text/color-font` SVG-glyph cases cover selection, joining, coordinates and direction
  across the renderer variants. The release's sixth case, `writing-mode=tb`, is not in the corpus
  yet: placement agrees with its reference, and the sub-pixel details of its small glyphs exceed
  the pixel limit on both renderers. `OpenTypeSvgGlyphPlacementTest` covers the vertical origin
  directly.

Focused `SbixGlyph` tests cover PNG admission, premultiplication, strike selection, `dupe` bounds,
origins and malformed/unsupported fallback. `BitmapGlyphPaintOrderTest` covers same-face outline and
bitmap ordering, fill/stroke order, transforms, budgets, stretched-path outline fallback and the
scalable contours of text clips.
`OpenTypeSvgGlyphTest`, `OpenTypeSvgGlyphPlacementTest` and `OpenTypeSvgGlyphRendererTest` cover
table, gzip, element, depth, byte, per-text and image-size bounds at the bound, exact placement
and ink bounds, context paint, internal styling, refused content, shared-document isolation,
cancellation and retry, paint order, backend-native payloads and zero Geode readback.

### Migration / Rollout

1. FontManager's bitmap-only faces remain full-tier; trusted scalable faces with supported sbix
   strikes are usable in both tiers.
2. OpenType SVG glyph rendering is automatic in both tiers when the resolved face passes that
   tier's trust policy and has an admitted document. It shares the frame text budget and fails
   closed to the next glyph representation.
3. The CBDT/CBLC path is gated by `DONNER_TEXT_FULL`; the shared sbix and OpenType SVG paths have no
   full-tier gate.

### Estimated Complexity

| Component | Effort | Risk |
|-----------|--------|------|
| FontManager bitmap-only fonts | Small | Low — isolated change |
| TextShaper bitmap extraction | Medium | Medium — FreeType bitmap API |
| RendererTinySkia bitmap drawing | Medium | Low — reuses image drawing |
| Scaling / positioning | Small | Medium — coordinate mapping |
| **Total** | **~Medium** | |
