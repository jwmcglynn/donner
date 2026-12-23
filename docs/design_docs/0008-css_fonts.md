# Design: CSS Fonts Support

**Status:** Partial - core properties (`font-family`, `font-size`, `font-weight`, `font-style`,
`font-stretch`, `font-variant` small-caps, `font-size-adjust`, `font-variation-settings`,
`font-optical-sizing`, `line-height`), the `font` shorthand and matching are implemented;
`font-feature-settings`, variable CFF2 and `unicode-range` remain unimplemented.
**Standard:** [CSS Fonts Level 4](https://www.w3.org/TR/css-fonts-4/)
**Related:** [text/0052-overview.md](text/0052-overview.md)

## Summary

CSS Fonts Level 4 defines font selection, loading, and rendering properties. SVG uses these
as presentation attributes on text elements. This document tracks our support level and
implementation plan for CSS font properties within the donner SVG renderer.

## Current Support

### Implemented Properties

| Property | Status | Notes |
|----------|--------|-------|
| `font-family` | Implemented | Parsed as comma-separated list. Resolved via `FontManager::findFont()` against registered `@font-face` rules. Falls back to embedded Public Sans. |
| `font-size` | Implemented | Supports `px`, `em`, `%`, and other CSS length units, absolute-size keywords (`xx-small`–`xx-large`), and `larger`/`smaller` relative keywords. Inherited. |
| `font-weight` | Implemented | Supports `normal` (400), `bold` (700), numeric 100-900, and `bolder`/`lighter` relative keywords. Per-span resolution selects weight-matched font from registered `@font-face` rules. |
| `font-style` | Implemented | `normal`, `italic`, `oblique` parsed (`PropertyRegistry`) and used in `FontManager::findFont(family, weight, style, stretch)` matching. |
| `font-stretch` | Implemented | Keyword and percentage values parsed; used in font matching. |
| `font-variant` | Partial | `normal`/`small-caps` parsed; small-caps synthesized in the base tier, native `smcp` OpenType feature used in the full tier. Other CSS Fonts 4 sub-values (`all-small-caps`, `petite-caps`, etc.) not supported. |
| `font-variation-settings` | Implemented | Inherited `normal` or a bounded list of axis tag/number pairs. Explicit coordinates override registered axes derived from the other font properties. |
| `font-optical-sizing` | Implemented | Inherited `auto`/`none`; `auto` supplies the used font size to the `opsz` axis. An explicit `opsz` coordinate has higher priority. |
| `font-size-adjust` | Implemented | Inherited `none` or a nonnegative aspect value. The used font size is adjusted from the resolved face's x-height. |
| `line-height` | Implemented | Inherited `normal`, number, percentage or nonnegative length. Supplies the line advance for wrapped text. |
| `font` | Implemented | Expands style, variant, weight, stretch, size, line height and family, and resets the other supported font longhands at the shorthand's cascade priority. |

### Not Registered

| Property | CSS Fonts 4 Section | Priority | Notes |
|----------|---------------------|----------|-------|
| `font-synthesis` | [3.8](https://www.w3.org/TR/css-fonts-4/#font-synthesis) | Low | Controls synthetic bold/italic. Not commonly used in SVG. |
| `font-feature-settings` | [6.12](https://www.w3.org/TR/css-fonts-4/#font-feature-settings-prop) | Medium | Direct OpenType feature control (`"liga" 0`, `"smcp" 1`). Passes to HarfBuzz `hb_feature_t`. |
| `font-palette` | [7.1](https://www.w3.org/TR/css-fonts-4/#font-palette-prop) | Low | Color font palette selection. |

## `@font-face` Support

### Current State

`@font-face` rules are supported with the following descriptors:

| Descriptor | Status | Notes |
|-----------|--------|-------|
| `font-family` | Implemented | Family name for matching. |
| `src` | Partial | `Data` (inline bytes) supported. `url()` and `local()` not implemented. |
| `font-weight` | Implemented | Stored in `FontFace::fontWeight`. Weight matching in `findFont(family, weight)`. |
| `font-style` | Implemented | Stored in `FontFace::fontStyle`. Style matching in `findFont(family, weight, style, stretch)`. |
| `font-stretch` | Implemented | Stored on `FontFace`. Stretch matching in `findFont(family, weight, style, stretch)`. |
| `font-display` | Not applicable | Only relevant for web loading behavior. |
| `unicode-range` | Not implemented | Would enable per-codepoint font fallback. |

### Font Matching Algorithm

CSS Fonts 4 [Section 4.7](https://www.w3.org/TR/css-fonts-4/#font-matching-algorithm)
defines a multi-step matching algorithm:

1. **Family** — match by `font-family` name
2. **Style** — prefer matching `font-style` (italic, oblique, normal)
3. **Weight** — closest numeric weight match
4. **Stretch** — closest width match

Our current implementation:
- Step 1: ✅ Exact family name match
- Step 2: ✅ Style matching (`findFont(family, weight, style, stretch)`)
- Step 3: ✅ Basic closest-weight match via `abs(face.fontWeight - weight)`
- Step 4: ✅ Stretch matching

## Implementation Plan

Phase 1 (font-style) is complete: `FontStyle` is a `PropertyRegistry` property and a `FontFace`
descriptor, and `FontManager::findFont(family, weight, style, stretch)` matches on it.

### Font shorthand

The `font` shorthand accepts the supported optional style, variant, weight and absolute stretch
values followed by size, optional line height and family. It expands transactionally and resets
the other supported font longhands at the shorthand's cascade priority.

### Phase 3: font-feature-settings (Medium Priority)

Pass OpenType feature settings to HarfBuzz via `hb_feature_t`. Parse format:
`font-feature-settings: "liga" 0, "smcp" 1`

**`TextBackendFull` changes:**
Store parsed features in `TextLayoutParams` and pass to `hb_shape()`:
```cpp
hb_shape(hbFont, chunkBuf, features.data(), features.size());
```

### Variable fonts

The shared text engine derives `wght`, `wdth`, `opsz`, `ital`, and `slnt` coordinates from the
higher-level font properties, then applies `font-variation-settings` overrides. The full tier keeps
FreeType outline extraction and HarfBuzz shaping on the same instance. The base tier decodes a
bounded trusted TrueType subset: simple `glyf` variation outlines, HVAR advances, and supported
GPOS pair adjustments. A varied pair is used only when both glyphs have coherent variable outlines
and horizontal advances. Otherwise the pair, outlines and advances use the default instance.
Composite glyphs, such as many accented letters, are one such case: the base tier draws them at the
default instance even beside varied letters. The full tier varies them.

The matched `@font-face` rule limits the automatic `wght` and `wdth` coordinates to its declared
`font-weight` and `font-stretch` ranges. An omitted descriptor sets no limit, and explicit
`font-variation-settings` values keep the font's own range.

In the full tier Donner bounds the variation work of document fonts itself. When a font is loaded,
Donner checks its number of axes and named instances, the work to select an instance (`avar`, with
its variation store, and `MVAR`), the size of its variation stores, and the variation data that
shaping reads (`FeatureVariations` in GSUB and GPOS, and the GDEF variation store). The limits were
set well above the values measured on common variable fonts. A font over any of them is drawn at its
default instance and otherwise works normally: its kerning, ligatures and glyph classes stay.
Selecting an instance, shaping, and loading varied glyphs count towards the limits for a layout, and
varied outlines also count towards the limit for a frame. A varied GPOS value reads at most 64
regions, so it multiplies the positioning work that a static font already has by at most that
number; a layout counts one such value for each glyph.

Donner does not load a document font whose tables overlap its table directory, which the format does
not allow. Like any other invalid font, it falls back to the next source of its `@font-face` rule,
and then to the usual fallback font. An unusual CFF2 top dictionary removes the CFF2 outlines of a
document font. A static document font whose GSUB or GPOS has `FeatureVariations` is shaped with them
at the default position, as OpenType specifies.

The text libraries do not see variation tables that are empty or malformed, `cvar`, which only
adjusts hinting, or COLR variations; Donner loads glyphs without hinting and does not draw COLR
variations. Conditions on single lookups, from later versions of `FeatureVariations`, are ignored,
and the feature substitutions in the same table still apply. When HVAR alone could supply an
advance, the glyph's outline data still counts.

Variable CFF2, `@font-face` variation defaults, named-instance descriptors, and variable vertical
or font-wide metrics remain unsupported.

## Font Fallback

### Current Implementation

Per-cluster font fallback, following CSS per-character font matching. Each text chunk is shaped
with the span's primary face (its first available family) first. Only when that produces
`.notdef` glyphs is the chunk split into clusters: a base codepoint with its nonspacing marks and
joined codepoints, never splitting a cluster the shaper merged, such as an Indic syllable. Each
cluster the primary face cannot render takes the first face that covers every codepoint in it,
trying the span's remaining families and then every registered face at the span's weight, style
and stretch. Coverage is checked by shaping single codepoints, memoized per face and codepoint for
each text element and bounded by a grant of 32 queries per byte of text, raised for each element to
at least one query per fallback candidate plus one, so a short span can try every face once.
Joiners and variation selectors never force a fallback. Adjacent clusters that share a face are
shaped together, each as one part of its chunk: the chunk is HarfBuzz's pre- and post-context, so
joining continues across faces. A range with no script of its own takes the chunk's direction,
script and language, except that one containing decimal digits in horizontal text runs left to
right; a strong left-to-right range in a vertically shaped chunk is shaped vertically; a strong
right-to-left range keeps its own horizontal direction. A chunk's direction and script are detected
once for all its ranges. The run keeps the primary face for its em box, baseline tables and
decorations, and each fallback glyph records its face in `TextGlyph::font`.

Known differences from CSS per-character matching: an emoji with VS16 does not prefer an emoji
presentation face, `font-size-adjust` is computed from the primary face for every glyph, no
canonically equivalent sequence is tried, the simple text tier groups clusters only by nonspacing
marks and zero-width joiners, Geode drops vector fallback glyphs when the primary face has only
bitmap glyphs, and without a bidi algorithm a chunk keeps one base direction, so mixed-direction
text within one face's range is not reordered.

### Planned Improvements

1. **`unicode-range` matching** — CSS Fonts 4 `@font-face` `unicode-range` descriptor
   enables per-codepoint font selection without probing each font's cmap.

2. **Coverage by cmap lookup:** Checking coverage through each face's character map instead of
   shaping one codepoint per query.

3. **System font access** — Currently only `@font-face` registered fonts are available.
   System font enumeration would enable `local()` font sources.

## Resvg Test Coverage

Font-related resvg status in the full-text tier (`--config=text-full`). Living
reference: regenerate with
`bazel test //donner/svg/renderer/tests:resvg_test_suite_max` and read
`bazel-testlogs/.../resvg_test_suite_max/test.xml` (enabled = `status="run"`,
disabled = `status="notrun"`). The suite is green, so every enabled test passes.

| Test Group | Enabled passing | Disabled | Notes |
|-----------|-----------------|----------|-------|
| `a-font-weight-*` | 12/12 | 0 | Now passing at default params (the old 18K-threshold override is gone) |
| `a-font-size-*` | 20/20 | 0 | Keyword + relative-unit support landed; `named-value{,-without-a-parent}` pass via blessed goldens (CSS Fonts L4 differs from resvg — see [0009](0009-resvg_test_suite_bugs.md)) |
| `e-tspan-*` | 24/24 | 7 | `e-tspan-006` (bold) and `e-tspan-024` (bold + text-anchor) now pass; `e-tspan-028` (mixed font-size) is among the 7 disabled |
