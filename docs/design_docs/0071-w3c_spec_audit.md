# Design: W3C Specification Audit and Gap Closure

**Status:** In progress. The audit is a source reading: ledger rows marked `[r2]` cite revision
`f75686728`, the others `b39a524a2`, and nothing was built or executed for it. Milestone 1 is
complete and three defects rated high remain. The ledgers under
[`docs/spec_audit/`](../spec_audit/README.md) hold the evidence; the plan below orders the work.
**Author:** Claude Fable 5.2
**Drafted by:** Claude Fable 5.2 and Claude Opus 5.5
**Created:** 2026-11-14

## Summary

This document reports a row-by-row audit of Donner against the SVG 2 Candidate Recommendation
Snapshot of 06 October 2026 and against the latest published W3C Technical Report of each
specification SVG 2 depends on: CSS syntax, values, selectors, cascade, color, transforms, text,
fonts, writing modes, Filter Effects, CSS Masking, Compositing and Blending, XML with its companion
specifications, and the WOFF font containers. It also compares the SVG 2 feature set with the
vendored resvg test suite to find features that no portable test exercises.

The audit is inventory driven. Every element in the CR element index, every row of the CR attribute
index, every property in the CR property index and every property the styling chapter requires has a
matrix row, as does every keyword or grammar alternative of each property. For each dependent
specification a feature inventory was derived from its own text (productions, algorithms, value
definitions, numbered rules) and each inventory item has a row. Each row records the specification
anchor, the requirement, the Donner code that parses it, the Donner code that consumes it, the tests
that assert it, and a class.

Everything in this document is the result of reading source and the dated specification text. Ledger
rows whose Notes start with `[r2]` cite lines at revision `f75686728`; the others cite `b39a524a2`.
No code was built and no test was run. A behavioral claim is a code-reading result until a test
confirms it.

The matrix has 4,141 rows in 17 ledgers:

| Class                 | Rows  | Meaning                                                                |
| --------------------- | ----- | ---------------------------------------------------------------------- |
| `conformant`          | 2,026 | The code was read and a named test asserts the behavior.               |
| `conformant-untested` | 279   | The code was read and matches; no test asserts it.                     |
| `partial`             | 534   | Implemented with named missing values, cases or sub-features.          |
| `divergent`           | 160   | Implemented, and behaves differently from the specification.           |
| `missing`             | 711   | Not implemented.                                                       |
| `not-applicable`      | 356   | Outside what a script-free XML renderer must do, with a stated reason. |
| `spec-ambiguity`      | 44    | The text is unclear, or two normative texts conflict.                  |
| `legacy`              | 31    | Donner implements something the CR or the dependent TR removed.        |

These counts are not a conformance percentage;
[Audit Totals and How to Read Them](#audit-totals-and-how-to-read-them) explains why. Of the 1,405
`partial`, `divergent` and `missing` rows, 6 are rated high impact, 137 medium and 1,262 low. The 6
high rows describe 3 distinct defects.

The findings that matter most, those against the CR's own chapters first:

- **Conditional rules are dropped.** The styling chapter requires `@media`. Donner discards every
  `@media` block whole, including `@media all`, and every `@supports` block, and applies a `style`
  element with `media="print"` on screen.
- **Required pseudo-classes discard the whole rule.** `:link`, `:visited`, `:hover`, `:active`,
  `:focus` and `:lang()` are selector errors, so `a, a:hover { fill: blue }` styles nothing.
- **External style sheets named by `<?xml-stylesheet?>` or an HTML `link` are not loaded.** The
  instruction parses and is then discarded.
- **An invalid presentation attribute inherits.** The CR gives it the property's initial value, so
  `<g fill="red"><rect fill="bogus"/></g>` is black in the CR and red in Donner.
- **Clip paths have two geometry defects.** `clip-rule` on the clipped element changes the clip, and
  a child transform inside `clipPathUnits="objectBoundingBox"` applies in the wrong order.
- **Hit testing ignores clips and treats text as one box.** Clipped-away area captures events, and a
  `tspan` or a link inside text is never the target.
- **`viewBox` with surrounding white space is dropped,** which changes the scale of the document.
- **Wrapped SVG text is incomplete.** With `inline-size`, positioning lists still apply, lines break
  only after spaces, and text is not reordered bidirectionally.
- **Fonts are the largest area outside the CR's own chapters.** Generic families such as `monospace`
  draw one fallback face unless the host maps them, and the basic text backend never uses
  `@font-face` fonts.

Core static rendering is otherwise in good shape. Inheritance and cascade order, custom properties,
math functions, cascade layers, path data, basic shapes, transforms, `use` style scoping,
`preserveAspectRatio`, fills, strokes, all sixteen Level 1 blend modes plus Level 2 `plus-lighter`,
`clipPath`, `mask` elements, gradients, patterns, markers and every filter primitive are implemented
on both renderers, with the edge-case gaps listed per area below.

## Goals

- Record, for every element, attribute, property, value and feature of the SVG 2 CR of 06 October
  2026 and of the latest published version of each dependent specification, whether Donner conforms,
  with source evidence for both the parse step and the consuming step.
- Separate the kinds of finding: missing implementation, partial implementation, divergent behavior,
  conformant code with no asserting test, specification ambiguity, and legacy behavior.
- Record where the two renderers (the CPU renderer and the Geode GPU renderer) or the two text
  backends (the basic backend and the HarfBuzz backend) disagree with each other.
- List the SVG 2 behaviors that the resvg suite does not assert, and name the cases to author for
  the Donner SVG suite described in [0057](0057-donner_svg2_test_suite.md).
- Turn the findings into ordered work items with engineer-day ranges, so each milestone can become
  its own implementation slice.

## Non-Goals

- Fixing any gap in this change. Every milestone is a later slice with its own tests and review.
- Executed conformance results. Each behavioral claim is a code-reading result. Rows that could not
  be settled by reading are listed in each ledger's "Unverified" section.
- A conformance percentage. Row counts measure how finely a specification was itemized, not how much
  of it Donner implements.
- Auditing Editor's Drafts. Dependent specifications are read at their latest published Technical
  Report. SVG Animations Level 2 has no published TR, so its Editor's Draft was read and those rows
  carry draft status.
- Script execution, the SVG DOM as Web IDL, HTML rendering inside `foreignObject`, and platform
  accessibility APIs. Donner is an XML-only renderer without a script engine or an HTML layout
  engine. These have `not-applicable` rows that name the C++ counterpart where one exists.
- Replacing [`docs/svg2_audit.md`](../svg2_audit.md). That ledger tracks requirement-level test
  evidence against the Editor's Draft. This audit is an inventory against the published CR and its
  dependencies.

## Next Steps

- Decide the items under [Open Questions](#open-questions) that gate Milestone 4: the invalid
  presentation attribute rule and the viewport a static render uses for media queries.
- Finish Milestone 2. For each item write the failing test first, on both renderers where the defect
  is in rendering, then fix it and update the ledger rows listed for the item.
- Start the media query engine in Milestone 4, which closes the one high-impact defect against the
  CR's own text.
- Run Milestone 3 in parallel: author the P1 suite cases so later milestones have portable tests to
  turn green.

## Implementation Plan

Estimates are engineer-day ranges per work item, where a work item is one change that closes a group
of matrix rows. They are not sums of the per-row sizes in the ledgers: a missing property
contributes one row per value, and one parser fix can close thirty rows. Ranges cover the work that
is left, with the tests and the ledger update. They are planning numbers, not commitments. An item
that closes matrix rows lists their keys; a key ending in `*` is a prefix. Milestone 3 items author
tests and close no rows, so they cite TC and RC identifiers instead. An item that waits on a
decision has no range and says so. A completed item keeps its row keys as the record of its scope;
any residual, with its impact, is described in the row. Three have a medium residual that a later
item closes: `feat:svg2/styling-css-xml-stylesheet-pi` and
`feat:svg2/coords-transform-property-support` in Milestone 5, and `prop:color` in Milestone 6.

- [x] **Milestone 1: small fixes with high impact**. Complete.
  - [x] Inheritance: use the parent's computed value only when the element has no cascaded value,
        and remove the nine per-property repairs.
        `feat:css-cascade-4/inheritance-parent-priority-overrides-child`,
        `feat:css-cascade-4/value-stage-specified` in
        [selectors_cascade](../spec_audit/selectors_cascade.md);
        `feat:svg2/painting-inherited-value-vs-declared-value` in
        [painting_properties](../spec_audit/painting_properties.md);
        `feat:css-cascade-4/inheritance-ignores-specificity` in
        [styling_properties](../spec_audit/styling_properties.md).
  - [x] Treat `xml` as the XML declaration only when followed by white space or `?>`, so
        `<?xml-stylesheet?>` and other `xml`-prefixed processing instructions parse.
        `feat:xml/prod-17-PITarget`, `feat:xml-stylesheet/pi-recognition`,
        `feat:svg2-conform/interpreter-xml-constructs` in
        [xml_data_formats](../spec_audit/xml_data_formats.md);
        `feat:svg2/xml-stylesheet-processing-instruction` in
        [structure](../spec_audit/structure.md); the parse half of
        `feat:svg2/styling-css-xml-stylesheet-pi` in
        [styling_properties](../spec_audit/styling_properties.md).
  - [x] XML limits: measure expanded entity output instead of unread input; stop counting predefined
        and numeric references, which cannot amplify; set the default node limit by decision and
        stop counting ignorable white space toward it.
        `feat:xml/limit-entity-expansion-bytes`, `feat:xml/entity-internal-general-content`,
        `feat:xml/entity-internal-general-attvalue`, `feat:xml/avn-entityref-recursive`,
        `feat:xml/limit-entity-substitution-count`, `feat:xml/limit-tree-nodes` in
        [xml_data_formats](../spec_audit/xml_data_formats.md).
  - [x] Apply style sheets from several `style` elements in document order.
        `feat:svg2/style-multiple-sheets-order` in [structure](../spec_audit/structure.md);
        `feat:svg2/styling-style-element-multiple-sheet-order` in
        [styling_properties](../spec_audit/styling_properties.md);
        `feat:css-cascade-4/order-of-appearance-multiple-style-elements`,
        `feat:css-cascade-4/value-stage-cascaded` in
        [selectors_cascade](../spec_audit/selectors_cascade.md).
  - [x] Compose adjacent CSS transform functions left to right.
        `feat:css-transforms-1/transform-function-list-order`, `prop:transform`,
        `feat:svg2/coords-transform-property-support` in
        [transforms_coordinates](../spec_audit/transforms_coordinates.md).
  - [x] Transform reference box: place the view-box reference box at the user-space origin, use the
        nearest viewport for `use` and nested `svg`, and apply `use` `x` and `y` as a translation
        after the element's transform.
        `feat:css-transforms-1/view-box-reference-box-origin`,
        `feat:css-transforms-1/reference-box-of-sized-elements`, `val:transform-box/view-box`,
        `prop:transform-origin` in
        [transforms_coordinates](../spec_audit/transforms_coordinates.md);
        `feat:svg2/use-xy-translate` in [structure](../spec_audit/structure.md).
  - [x] Give `href` precedence over `xlink:href` on every element through the logic `use` already
        has. `feat:xlink/href-precedence#2` in
        [xml_data_formats](../spec_audit/xml_data_formats.md); `attr:href@a` in
        [structure](../spec_audit/structure.md); `feat:svg2/href-over-xlink-href-precedence`,
        `attr:href@linearGradient`, `attr:href@radialGradient`, `attr:href@pattern` in
        [paint_servers_markers_images](../spec_audit/paint_servers_markers_images.md);
        `feat:svg2/textpath-href-over-xlink-href` in [text_layout](../spec_audit/text_layout.md);
        `attr:href@feImage`, `attr:xlink:href@feImage` in
        [filters_generators_lighting](../spec_audit/filters_generators_lighting.md).
  - [x] Accept `transform: none`. `val:transform/none` in
        [transforms_coordinates](../spec_audit/transforms_coordinates.md).
  - [x] Apply a selector list at the specificity of its most specific matching member.
        `feat:selectors-4/specificity-selector-list-most-specific-match` in
        [selectors_cascade](../spec_audit/selectors_cascade.md).
  - [x] Correct the `hwb()` conversion and add `rebeccapurple`.
        `feat:css-color-4/hwb-to-srgb`, `val:color/hwb()`, `val:color/named-colors`,
        `feat:css-color-4/resolving-srgb-values` in
        [color_compositing](../spec_audit/color_compositing.md).
  - [x] Read the whole `font-family` descriptor of `@font-face`, not its first token.
        `feat:css-fonts-4/font-face-font-family` in
        [text_font_properties](../spec_audit/text_font_properties.md).
  - [x] Resolve `hsl()` in the `color` property, with a regression test on both renderers.
        `feat:css-color-4/color-property-hsl-storage`, `prop:color`,
        `feat:css-color-4/non-rgba-storage-paths` in
        [color_compositing](../spec_audit/color_compositing.md).
- [ ] **Milestone 2: remaining small defects with visible effect (17.5 to 31 days)**
  - [ ] Clipping and masking correctness: `clip-rule` on the referencing element must not change the
        clip; apply the bounding-box mapping after the child transform for
        `clipPathUnits="objectBoundingBox"`; ignore `display`, `opacity` and `filter` on the `mask`
        element (3 to 5 days). `prop:clip-rule`,
        `feat:css-masking-1/clip-rule-referencing-element-ignored`,
        `val:clipPathUnits/objectBoundingBox`,
        `feat:css-masking-1/mask-display-opacity-filter-not-applied` in
        [clipping_masking](../spec_audit/clipping_masking.md).
  - [x] Mask and pattern content inherits from the element's own ancestors.
        `feat:css-masking-1/mask-property-inheritance` in
        [clipping_masking](../spec_audit/clipping_masking.md);
        `feat:css-cascade-4/inheritance-through-pattern-element` in
        [selectors_cascade](../spec_audit/selectors_cascade.md).
  - [x] `gradientTransform` and `patternTransform` through `href`.
        `feat:svg2/gradient-href-gradientTransform`, `feat:svg2/pattern-href-patternTransform` in
        [paint_servers_markers_images](../spec_audit/paint_servers_markers_images.md).
  - [ ] Copy a derived pattern's `preserveAspectRatio` through `href` when it has no `viewBox` of
        its own (0.5 to 1 day). `feat:svg2/pattern-href-viewBox-preserveAspectRatio` in
        [paint_servers_markers_images](../spec_audit/paint_servers_markers_images.md).
  - [ ] Hit testing: exclude clipped-away area and correct the stroke band and its bounds check (2
        to 4 days). `feat:svg2/interact-hit-clip-path`, `feat:svg2/interact-hit-stroke-region`,
        `val:pointer-events/visibleStroke` in
        [interactivity_accessibility](../spec_audit/interactivity_accessibility.md);
        `feat:css-masking-1/clip-pointer-events` in
        [clipping_masking](../spec_audit/clipping_masking.md).
  - [ ] Attribute and declaration parsing: accept surrounding white space in `viewBox`,
        `preserveAspectRatio` and number attributes; match property names case-insensitively;
        require units in the CSS declarations that still accept bare numbers (2 to 4 days).
        `feat:svg2/coords-viewbox-surrounding-whitespace`,
        `feat:svg2/coords-par-surrounding-whitespace` in
        [transforms_coordinates](../spec_audit/transforms_coordinates.md);
        `feat:svg2-types/other-attr-css-grammar-parsing`,
        `feat:css-syntax-3/declaration-name-case-insensitive`,
        `feat:css-values-4/unitless-nonzero-length-in-css` in
        [css_syntax_values](../spec_audit/css_syntax_values.md).
  - [ ] Structure: downgrade an element child of `style` to a warning; honor `symbol` `refX` and
        `refY` with a non-zero `viewBox` origin, an alignment offset or no `viewBox` (2 to 3 days).
        `feat:svg2/style-child-element-error`, `feat:svg2/symbol-refxy-placement` in
        [structure](../spec_audit/structure.md).
  - [ ] Markers on a `non-scaling-stroke` shape scale by the unscaled stroke (1 to 2 days).
        `feat:svg2/painting-vector-effect-markers` in
        [painting_properties](../spec_audit/painting_properties.md);
        `feat:svg2/marker-units-strokeWidth-scale` in
        [paint_servers_markers_images](../spec_audit/paint_servers_markers_images.md).
  - [ ] SVG used as an image: honor `overflow` on `image` and isolate the embedded document (2 to 3
        days). `feat:svg2/image-overflow` in
        [paint_servers_markers_images](../spec_audit/paint_servers_markers_images.md);
        `feat:compositing-1/image-content-is-isolated` in
        [color_compositing](../spec_audit/color_compositing.md).
  - [ ] Filter arithmetic: use the default divisor when `divisor="0"`; fix the seed truncation and
        the lighting edge factors (3 to 5 days). `val:divisor/zero-uses-default` in
        [filters_core](../spec_audit/filters_core.md);
        `feat:filter-effects-1/turbulence-seed-setup`,
        `feat:filter-effects-1/lighting-surface-normal-edges`,
        `feat:filter-effects-1/lighting-surface-normal-corners` in
        [filters_generators_lighting](../spec_audit/filters_generators_lighting.md).
  - [ ] Renderer parity: draw the zero-length closed subpath cap on the GPU renderer (1 to 2 days).
        `feat:svg2/painting-stroke-zero-length-subpath` in
        [painting_properties](../spec_audit/painting_properties.md). The other rows in
        [Renderer and Backend Disagreements](#renderer-and-backend-disagreements) land with the
        milestone that owns their area.
  - [ ] Animation and linking details: ignore a non-positive `dur`; recognize XLink attributes by
        namespace URI (1 to 2 days). `attr:dur@animate, animateMotion, animateTransform, set` in
        [animation](../spec_audit/animation.md); `feat:xml-names/xlink-namespace-matching` in
        [xml_data_formats](../spec_audit/xml_data_formats.md).
  - [x] Remove the `arcs` value of `stroke-linejoin`. `val:stroke-linejoin/arcs` in
        [painting_properties](../spec_audit/painting_properties.md).
- [ ] **Milestone 3: Donner SVG suite coverage (20 to 33 days)**
  - [ ] Author the 14 P1 case groups listed under [Test Suite Work](#test-suite-work) (5 to 8 days).
        TC identifiers are in [test_coverage](../spec_audit/test_coverage.md).
  - [ ] Author the 34 P2 case groups that have no portable case (11 to 18 days).
  - [ ] Promote the existing unit and renderer-golden scenes for `vector-effect`, `pathLength`,
        `inline-size`, `white-space`, basic-shape clip paths and `fr` to portable SVG and PNG pairs
        (3 to 5 days).
  - [ ] Decide the open reference conflicts RC1, RC2 and RC6 and add their cited cases (1 to 2
        days).
  - [ ] Add the per-ledger "Tests to create" items as each milestone reaches their rows. No separate
        range: each is counted in the item that fixes its row.
- [ ] **Milestone 4: CSS engine (30 to 52 days)**
  - [x] A computed-value stage that keeps values symbolic until computed-value time, then custom
        properties and `var()` with cycle detection. `feat:css-variables-1/*` in
        [css_syntax_values](../spec_audit/css_syntax_values.md).
  - [ ] `calc()` and the other math functions in the consumers that still reject them: the `cursor`
        hotspot, `glyph-orientation-vertical` and `@font-face` descriptors (1 to 2 days).
        `feat:css-values-4/math-*` in [css_syntax_values](../spec_audit/css_syntax_values.md).
  - [ ] A media query engine with a defined evaluation environment, used by `@media`, the `style`
        element's `media` attribute and `@import` conditions; `@supports` by trial parsing (8 to 14
        days). `feat:css-conditional-3/*`, `feat:mediaqueries-4/*` in
        [css_syntax_values](../spec_audit/css_syntax_values.md); `feat:css-cascade-4/filtering`,
        `feat:css-cascade-4/at-import-media-query` in
        [selectors_cascade](../spec_audit/selectors_cascade.md); `attr:media@style` in
        [structure](../spec_audit/structure.md); `feat:svg2/styling-css-at-media`,
        `feat:svg2/styling-style-element-media` in
        [styling_properties](../spec_audit/styling_properties.md).
  - [ ] Pseudo-classes: parse the link, user-action, `:target`, `:lang()` and `:focus`
        pseudo-classes so rules survive, match them from host-supplied state, and drop a rule that
        contains an unsupported pseudo-element (5 to 9 days). `feat:selectors-4/link`,
        `feat:selectors-4/hover`, `feat:selectors-4/lang`,
        `feat:selectors-4/unsupported-pseudo-element-handling`, `feat:selectors-3/conformance-floor`
        in [selectors_cascade](../spec_audit/selectors_cascade.md);
        `feat:svg2/styling-css-pseudo-class-*` in
        [styling_properties](../spec_audit/styling_properties.md);
        `feat:svg2/interact-focus-pseudo-class`, `feat:svg2/interact-event-dynamic-pseudo-classes`
        in [interactivity_accessibility](../spec_audit/interactivity_accessibility.md).
  - [x] Cascade layers, including `@import layer()`. `feat:css-cascade-5/layer-*` in
        [selectors_cascade](../spec_audit/selectors_cascade.md).
  - [ ] `revert`, `revert-layer` and `all`, which need the cascade to keep a winner per origin and
        per layer (3 to 5 days). `feat:css-cascade-4/keyword-revert`,
        `feat:css-cascade-5/keyword-revert-layer`, `feat:css-cascade-4/all-property` in
        [selectors_cascade](../spec_audit/selectors_cascade.md).
  - [ ] Namespace-aware and case-sensitive selector matching with `@namespace` (4 to 7 days).
        `feat:selectors-4/default-namespace-unprefixed-type-selector`,
        `feat:selectors-4/ns-prefix-type-selector`, `feat:selectors-4/ns-none-type-selector`,
        `feat:selectors-4/case-sensitivity-element-names` in
        [selectors_cascade](../spec_audit/selectors_cascade.md); `feat:css-namespaces-3/*` in
        [css_syntax_values](../spec_audit/css_syntax_values.md).
  - [ ] Block parsing per the current CSS Syntax text, then nesting (5 to 8 days).
        `feat:css-syntax-3/consume-block-contents`, `feat:css-syntax-3/parse-block-contents`,
        `feat:css-nesting-1/*` in [css_syntax_values](../spec_audit/css_syntax_values.md).
  - [ ] Resolve font-relative and viewport units against the element in the consumers that still use
        default metrics: markers, mask and filter regions, filter primitive subregions, gradients
        and pattern tiles (3 to 5 days). `feat:css-values-4/unit-em`, `feat:css-values-4/unit-rem`
        in [css_syntax_values](../spec_audit/css_syntax_values.md).
  - [ ] Decide and implement the invalid presentation attribute rule (1 to 2 days).
        `feat:svg2/styling-presattr-invalid-value-initial` in
        [styling_properties](../spec_audit/styling_properties.md);
        `feat:svg2/painting-presentation-attribute-invalid-value` in
        [painting_properties](../spec_audit/painting_properties.md);
        `feat:svg2-types/invalid-presentation-attr-as-initial` in
        [css_syntax_values](../spec_audit/css_syntax_values.md).
- [ ] **Milestone 5: structure, coordinates and linking (21 to 39 days)**
  - [ ] `transform-box` and the individual `translate`, `rotate` and `scale` properties (4 to 8
        days). `prop:transform-box`, `val:transform-box/fill-box`, `prop:translate`, `prop:rotate`,
        `prop:scale` in [transforms_coordinates](../spec_audit/transforms_coordinates.md).
  - [x] Style scoping for `use` shadow trees. `feat:svg2/use-style-rule-scoping` in
        [structure](../spec_audit/structure.md);
        `feat:css-scoping-1/shadow-tree-style-encapsulation` in
        [selectors_cascade](../spec_audit/selectors_cascade.md).
  - [ ] Applying `view` targets, `svgView()` and media fragments, with an API to render a document
        at a view (5 to 8 days). `el:view`, `feat:svg2/fragment-*` in
        [structure](../spec_audit/structure.md); `feat:svg2/image-fragment-only-href`,
        `feat:svg2/image-media-fragments` in
        [paint_servers_markers_images](../spec_audit/paint_servers_markers_images.md).
  - [ ] External style sheets: load `xml-stylesheet` targets and HTML-namespace `link` elements
        through the existing `@import` loader (3 to 6 days). `feat:xml-stylesheet/*` in
        [xml_data_formats](../spec_audit/xml_data_formats.md);
        `feat:svg2/styling-link-element-stylesheet` in
        [styling_properties](../spec_audit/styling_properties.md).
  - [ ] Bounding boxes over rendered descendants only, for `objectBoundingBox` units (1 to 2 days).
        `feat:svg2/coords-bbox-nonrendered-not-contributing`, `feat:svg2/coords-bbox-alg-container`
        in [transforms_coordinates](../spec_audit/transforms_coordinates.md).
  - [ ] Sizing: `auto` in the `width` and `height` XML attributes, the intrinsic ratio rules, and
        the `none | <length>` grammar of `path-length` with `pathLength` as its presentation
        attribute (2 to 4 days). `val:width/auto`, `val:height/auto`, `prop:path-length` in
        [shapes_paths](../spec_audit/shapes_paths.md);
        `feat:svg2/coords-intrinsic-ratio-ignores-preserveAspectRatio` in
        [transforms_coordinates](../spec_audit/transforms_coordinates.md).
  - [ ] `object-fit` and `object-position` on `image`; processing modes for static and animated
        hosts; `lang` resolution (6 to 11 days). `feat:svg2/image-object-fit-position` in
        [paint_servers_markers_images](../spec_audit/paint_servers_markers_images.md);
        `feat:svg2/processing-mode-static`, `feat:svg2/processing-mode-animated`,
        `feat:svg2/referencing-mode-image`, `feat:svg2/lang-xml-lang-precedence` in
        [structure](../spec_audit/structure.md).
- [ ] **Milestone 6: painting, paint servers and color (23 to 45 days)**
  - [ ] `color-interpolation` for gradient stops, and for compositing if kept in scope (3 to 7
        days). `prop:color-interpolation`, `feat:svg2/painting-color-interpolation-*` in
        [painting_properties](../spec_audit/painting_properties.md);
        `feat:svg2/gradient-color-interpolation-property` in
        [paint_servers_markers_images](../spec_audit/paint_servers_markers_images.md).
  - [ ] Color syntax at CSS Color 4: `oklab()`, `oklch()`, `color()`, `none` components, mixed
        number and percentage channels, system colors, gamut mapping (6 to 12 days).
        `val:color/oklab()`, `val:color/oklch()`, `val:color/color()`,
        `val:color/color()-display-p3`, `feat:css-color-4/color-type-grammar`,
        `feat:css-color-4/gamut-mapping` in [color_compositing](../spec_audit/color_compositing.md).
  - [ ] CSS Color 5 (`color-mix()`, relative colors, `light-dark()`), after Color 4 (8 to 15 days).
        `feat:css-color-5/*` and the Color 5 `val:color/*` rows in
        [color_compositing](../spec_audit/color_compositing.md).
  - [ ] Stroke parity and remaining painting gaps: closed-subpath dash seam, dash limits,
        `shape-rendering`, the at-risk `vector-effect` values, zero-stop and zero-size-box fallback
        rules (5 to 9 days). `feat:svg2/painting-stroke-dash-closed-subpath-seam`,
        `feat:svg2/painting-stroke-dash-resource-limits`, `prop:shape-rendering`,
        `prop:vector-effect` in [painting_properties](../spec_audit/painting_properties.md);
        `feat:svg2/stop-zero-stops`, `feat:svg2/gradient-zero-size-bbox` in
        [paint_servers_markers_images](../spec_audit/paint_servers_markers_images.md).
  - [ ] Standalone output backdrop, after the decision in Open Questions (1 to 2 days).
        `feat:svg2-render/standalone-document-white-backdrop` in
        [color_compositing](../spec_audit/color_compositing.md).
- [ ] **Milestone 7: masking and filters (30 to 55 days)**
  - [ ] The CSS `mask` shorthand, its longhands, multiple layers and image sources; `mask-border`
        only if wanted (20 to 35 days). `prop:mask`, `prop:mask-*`, `val:mask/*`,
        `val:mask-image/*`, `feat:css-masking-1/mask-image-css-images`,
        `feat:css-masking-1/multiple-mask-layers` in
        [clipping_masking](../spec_audit/clipping_masking.md).
  - [ ] `clip-path` grammar: a geometry box alone, `rect()`, `xywh()`, `shape()`, rounded polygons
        (4 to 8 days). `prop:clip-path`, `val:clip-path/*` in
        [clipping_masking](../spec_audit/clipping_masking.md).
  - [ ] The legacy `clip` property (1 to 2 days). `prop:clip`,
        `feat:svg2-render/stacking-context-clip-property` in
        [clipping_masking](../spec_audit/clipping_masking.md).
  - [x] `BackgroundImage`, `BackgroundAlpha`, `FillPaint` and `StrokePaint` on both renderers.
        `val:in/BackgroundImage`, `val:in/BackgroundAlpha`, `val:in/FillPaint`, `val:in/StrokePaint`
        in [filters_core](../spec_audit/filters_core.md).
  - [ ] A defined degradation when a filter exceeds a structural limit, in place of hiding the
        element; `kernelUnitLength`; nested `clip-path` on a `text` child of `clipPath` (5 to 10
        days). `feat:filter-effects-1/implementation-limits`, `el:feConvolveMatrix` in
        [filters_core](../spec_audit/filters_core.md); `feat:filter-effects-1/error-resource-limits`
        in [filters_generators_lighting](../spec_audit/filters_generators_lighting.md);
        `feat:css-masking-1/clip-path-on-clippath-child` in
        [clipping_masking](../spec_audit/clipping_masking.md).
- [ ] **Milestone 8: text and fonts (62 to 111 days)**
  - [ ] Bidi reordering for wrapped, pre-formatted and upright vertical text and for siblings of a
        `textPath`, and `direction` in every mode, continuing [0069](0069-bidi_text_layout.md) (6 to
        12 days).
        `feat:svg2/text-bidi-scope-all-layouts` in [text_layout](../spec_audit/text_layout.md);
        `feat:uax9/application-scope`, `prop:direction`, `val:direction/rtl` in
        [text_font_properties](../spec_audit/text_font_properties.md).
  - [ ] `unicode-bidi` embeddings and isolates in the same remaining layouts (2 to 4 days).
        `prop:unicode-bidi`, `val:unicode-bidi/*`, `feat:uax9/HL3-css-embedding-controls` in
        [text_font_properties](../spec_audit/text_font_properties.md).
  - [ ] Wrapped text rules: ignore positioning lists in auto-wrapped text, `line-height` on inline
        elements, UAX #14 line breaking, `text-overflow`, `text-align` (12 to 20 days).
        `feat:svg2/text-list-ignored-in-auto-wrap`, `feat:svg2/text-wrap-css-line-breaking`,
        `prop:text-overflow` in [text_layout](../spec_audit/text_layout.md); `prop:line-height`,
        `feat:css-text-3/line-breaking-uax14`, `prop:word-break`, `prop:text-align` in
        [text_font_properties](../spec_audit/text_font_properties.md).
  - [ ] Font selection: generic families, `font-variant` longhands, `font-feature-settings`,
        `font-variation-settings`, `@font-face` descriptors including `unicode-range` (18 to 30
        days). `prop:font-family`, `val:font-family/*`, `prop:font-variant*`,
        `prop:font-feature-settings`, `prop:font-variation-settings`, `feat:css-fonts-4/@font-face`,
        `feat:css-fonts-4/font-face-*` in
        [text_font_properties](../spec_audit/text_font_properties.md).
  - [ ] Font formats: COLR version 0 then version 1, color bitmaps from document fonts, variable
        document fonts (12 to 25 days). `feat:font-format/*` in
        [text_font_properties](../spec_audit/text_font_properties.md).
  - [ ] Baselines from font tables, CSS Inline alignment, UAX #50 orientation, `text-transform` case
        mapping (12 to 20 days). `prop:dominant-baseline`, `prop:alignment-baseline`,
        `val:text-orientation/mixed`, `prop:text-transform` in
        [text_font_properties](../spec_audit/text_font_properties.md).
  - [ ] Decide what the basic text backend does with document fonts and shaping. No range until the
        decision is made. `feat:svg2/text-font-fallback` in
        [text_layout](../spec_audit/text_layout.md); `feat:css-fonts-4/default-features` in
        [text_font_properties](../spec_audit/text_font_properties.md).
- [ ] **Milestone 9: interaction, accessibility and animation (16 to 29 days)**
  - [ ] Per-character text hit testing and links inside text; the nested link rule (4 to 7 days).
        `feat:svg2/interact-hit-text-character-cells`, `feat:svg2/interact-a-link-in-text`,
        `feat:svg2/interact-a-nested-links-inert` in
        [interactivity_accessibility](../spec_audit/interactivity_accessibility.md).
  - [ ] A focus model with `tabindex` order (4 to 8 days). `feat:svg2/interact-focus-*` in
        [interactivity_accessibility](../spec_audit/interactivity_accessibility.md).
  - [ ] Animation targets and timing: CSS-only properties as animation targets, the remaining
        animatable attributes, timing events, conditional processing on animation elements, the
        interval edge cases (8 to 14 days). `attr:attributeName@animate, animateTransform, set`,
        `val:attributeName/css-property`, `feat:svg-animations/*` in
        [animation](../spec_audit/animation.md).
  - [ ] An accessibility tree export for hosts, if wanted. No range until the decision is made.
        `attr:role@*` and `attr:aria-*` in
        [interactivity_accessibility](../spec_audit/interactivity_accessibility.md).
- [ ] **Milestone 10: XML and data formats (10 to 18 days)**
  - [x] UTF-16 input and byte order mark detection. `feat:xml/encoding-utf16` in
        [xml_data_formats](../spec_audit/xml_data_formats.md).
  - [ ] Well-formedness enforcement, after the decision in Open Questions; end-of-line and
        attribute-value normalization; entity replacement text rules (7 to 12 days).
        `feat:xml/error-recovery-policy`, `feat:xml/wfc-*`, `feat:xml/entity-*` in
        [xml_data_formats](../spec_audit/xml_data_formats.md).
  - [ ] Data URL parsing, multi-member gzip, the WOFF header rules (3 to 6 days). `feat:data-url/*`,
        `feat:svgz/multi-member-gzip` in [xml_data_formats](../spec_audit/xml_data_formats.md);
        `feat:woff1/*`, `feat:woff2/reserved-field` in
        [text_font_properties](../spec_audit/text_font_properties.md).

The open milestones sum to roughly 230 to 413 engineer-days, and Milestone 2 is under a tenth of
that. Of the three high-impact defects, conditional rules close in Milestone 4; generic font
families and the rest of `@font-face` close in Milestone 8.

## Background

Three existing documents overlap this one. [0057](0057-donner_svg2_test_suite.md) owns the Donner
SVG suite and the requirement-level ledger in `docs/svg2_audit.md`, which targets the SVG Working
Group Editor's Draft. [0058](0058-svg_static_subset_roadmap.md) inventories what remains for the
static subset from the resvg run. [0062](0062-svg_parity_completion.md) is the active completion
program for paint, text, clip and mask parity. [0069](0069-bidi_text_layout.md) is the bidi design
that Milestone 8 continues.

This audit adds three things those documents do not have: the published CR as the baseline, the
dependent specifications at their latest published level, and a row for every inventory item instead
of a row for every known problem.

## Audit Totals and How to Read Them

Row counts are an itemization, not a score. Three distortions are known.

- **Registration cross-check rows.** [styling_properties](../spec_audit/styling_properties.md)
  contains 160 rows that only check that a property the styling chapter names is registered: 72 with
  keys matching `feat:svg2/styling-presattr/*` (the presentation attribute table) and 88 with keys
  matching `feat:svg2/styling-required/*` (the required property list). The full property and value
  rows live in the ledger that owns each property. 78 of the 160 are `conformant-untested`, which is
  why that class is inflated in the styling ledger; the others are 57 `conformant`, 17 `missing`, 7
  `partial` and 1 `divergent`. Without these rows the matrix has 3,981 rows, of which 201 are
  `conformant-untested`.
- **One row per value.** A property that is wholly absent contributes its property row and one row
  per keyword or grammar alternative. 366 of the 711 `missing` rows are value rows and 66 are
  property rows. In [text_font_properties](../spec_audit/text_font_properties.md), 188 of the 254
  `missing` rows are value rows spread over 46 properties: 163 belong to the 37 properties that are
  missing outright, and 25 are missing values of 9 `partial` properties. The same holds for the mask
  longhands, the math functions, the media features and CSS Color 5. The opposite also occurs: 49
  `partial` rows in [interactivity_accessibility](../spec_audit/interactivity_accessibility.md) are
  `role` and the `aria-*` attributes, which are retained as attributes with no accessibility tree
  behind them, and 60 `not-applicable` rows there are event handler attributes.
- **The same defect in several ledgers.** A defect that two specifications describe has a row in
  each owning ledger. `@media` has four rows in three ledgers, for example. 119 keys appear in more
  than one ledger (240 rows), and more defects recur under different keys. Where
  ledgers rate the same defect differently this document says so and cites both rows.

Rows for the same behavior that the ledgers class or rate differently:

| Behavior                                         | Ledger rows                                                                                                                                                                                                                                                                                                                                                  | Difference                                                                                             |
| ------------------------------------------------ | ------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------ | ------------------------------------------------------------------------------------------------------ |
| Invalid presentation attribute                   | `feat:svg2/styling-presattr-invalid-value-initial` in [styling_properties](../spec_audit/styling_properties.md); `feat:svg2/painting-presentation-attribute-invalid-value` in [painting_properties](../spec_audit/painting_properties.md); `feat:svg2-types/invalid-presentation-attr-as-initial` in [css_syntax_values](../spec_audit/css_syntax_values.md) | medium against low                                                                                     |
| Unprefixed type selectors in a prefixed document | `feat:selectors-4/default-namespace-unprefixed-type-selector` in [selectors_cascade](../spec_audit/selectors_cascade.md); `feat:css-namespaces-3/default-namespace` in [css_syntax_values](../spec_audit/css_syntax_values.md)                                                                                                                               | medium against low                                                                                     |
| `:link` rejected                                 | `feat:selectors-4/link` in [selectors_cascade](../spec_audit/selectors_cascade.md); `feat:svg2/styling-css-pseudo-class-link` in [styling_properties](../spec_audit/styling_properties.md); `feat:svg2/link-pseudo-classes-and-ua-cursor` in [structure](../spec_audit/structure.md)                                                                         | medium against low                                                                                     |
| `style` `media` attribute ignored                | `feat:mediaqueries-4/style-element-media-attribute` in [css_syntax_values](../spec_audit/css_syntax_values.md); `attr:media@style` in [structure](../spec_audit/structure.md)                                                                                                                                                                                | `divergent` against `missing`, same behavior                                                           |
| `visibility: hidden` in a clip path              | `val:visibility/hidden` in [color_compositing](../spec_audit/color_compositing.md); `feat:svg2-render/visibility-hidden-in-clip` in [clipping_masking](../spec_audit/clipping_masking.md)                                                                                                                                                                    | `conformant` for painting and bounding boxes with the clip clause carved out, against `spec-ambiguity` |

This document uses the higher impact in each case.

Per ledger:

| Ledger                                                                        | Rows  | `conformant` | `conformant-untested` | `partial` | `divergent` | `missing` | `not-applicable` | `spec-ambiguity` | `legacy` | Non-conformant: high | medium | low   |
| ----------------------------------------------------------------------------- | ----- | ------------ | --------------------- | --------- | ----------- | --------- | ---------------- | ---------------- | -------- | -------------------- | ------ | ----- |
| [structure](../spec_audit/structure.md)                                       | 214   | 95           | 16                    | 38        | 6           | 16        | 39               | 3                | 1        | 0                    | 3      | 57    |
| [shapes_paths](../spec_audit/shapes_paths.md)                                 | 156   | 123          | 12                    | 13        | 3           | 0         | 2                | 3                | 0        | 0                    | 0      | 16    |
| [text_layout](../spec_audit/text_layout.md)                                   | 185   | 116          | 7                     | 27        | 8           | 8         | 8                | 3                | 8        | 0                    | 5      | 38    |
| [paint_servers_markers_images](../spec_audit/paint_servers_markers_images.md) | 199   | 143          | 12                    | 24        | 6           | 7         | 4                | 2                | 1        | 0                    | 0      | 37    |
| [clipping_masking](../spec_audit/clipping_masking.md)                         | 192   | 80           | 2                     | 18        | 7           | 76        | 5                | 4                | 0        | 0                    | 15     | 86    |
| [filters_core](../spec_audit/filters_core.md)                                 | 212   | 157          | 20                    | 17        | 5           | 4         | 4                | 4                | 1        | 0                    | 2      | 24    |
| [filters_generators_lighting](../spec_audit/filters_generators_lighting.md)   | 151   | 101          | 0                     | 18        | 15          | 7         | 2                | 6                | 2        | 0                    | 1      | 39    |
| [animation](../spec_audit/animation.md)                                       | 145   | 101          | 7                     | 20        | 2           | 8         | 6                | 1                | 0        | 0                    | 4      | 26    |
| [interactivity_accessibility](../spec_audit/interactivity_accessibility.md)   | 233   | 58           | 6                     | 69        | 9           | 22        | 68               | 1                | 0        | 0                    | 5      | 95    |
| [painting_properties](../spec_audit/painting_properties.md)                   | 191   | 140          | 12                    | 19        | 3           | 9         | 4                | 3                | 1        | 0                    | 1      | 30    |
| [text_font_properties](../spec_audit/text_font_properties.md)                 | 566   | 146          | 8                     | 113       | 7           | 254       | 23               | 1                | 14       | 2                    | 61     | 311   |
| [styling_properties](../spec_audit/styling_properties.md)                     | 375   | 170          | 92                    | 18        | 10          | 61        | 20               | 2                | 2        | 1                    | 9      | 79    |
| [css_syntax_values](../spec_audit/css_syntax_values.md)                       | 355   | 160          | 14                    | 58        | 17          | 76        | 30               | 0                | 0        | 2                    | 10     | 139   |
| [selectors_cascade](../spec_audit/selectors_cascade.md)                       | 200   | 96           | 4                     | 12        | 12          | 26        | 50               | 0                | 0        | 1                    | 6      | 43    |
| [color_compositing](../spec_audit/color_compositing.md)                       | 351   | 135          | 36                    | 16        | 14          | 101       | 43               | 5                | 1        | 0                    | 6      | 125   |
| [transforms_coordinates](../spec_audit/transforms_coordinates.md)             | 254   | 141          | 26                    | 22        | 6           | 17        | 38               | 4                | 0        | 0                    | 4      | 41    |
| [xml_data_formats](../spec_audit/xml_data_formats.md)                         | 162   | 64           | 5                     | 32        | 30          | 19        | 10               | 2                | 0        | 0                    | 5      | 76    |
| **Total**                                                                     | 4,141 | 2,026        | 279                   | 534       | 160         | 711       | 356              | 44               | 31       | 6                    | 137    | 1,262 |

`partial`, `divergent` and `missing` rows by impact and by the size recorded in the ledgers (S up to
2 days, M 3 to 7, L 8 to 20, XL above 20, for the row taken alone):

| Impact | Rows  | `partial` | `divergent` | `missing` |
| ------ | ----- | --------- | ----------- | --------- |
| high   | 6     | 3         | 0           | 3         |
| medium | 137   | 60        | 18          | 59        |
| low    | 1,262 | 471       | 142         | 649       |

| Size | S     | M   | L   | XL |
| ---- | ----- | --- | --- | -- |
| Rows | 1,032 | 267 | 100 | 6  |

562 of these 1,405 rows have a test that touches the area; 843 have none. Of the 2,305 rows in the
two conformant classes, 2,026 name an asserting test and 279 do not.

## Audit Method

**Inventory.** For SVG 2, the inventory is the CR's own indexes: all 63 elements of the element
index (`el:` keys), every row of the attribute index (`attr:` keys, 331 rows), every property of the
property index and every property the styling chapter requires (`prop:` keys, 190 rows), and each
keyword or grammar alternative of each attribute and property (`val:` keys, 1,230 rows). Prose rules
and algorithms of each chapter are feature rows (`feat:svg2/...`). For each dependent specification
the inventory is derived from that specification: grammar productions, numbered algorithms, value
definition tables and normative sentences each become a feature row keyed by the specification's
short name (2,327 `feat:` rows in all). Each ledger has an "Inventory" section that states the
derivation and lists the keys, so a missing row is detectable.

**Evidence standard.** A row cites the parse site and the consuming site as `path:line`, at revision
`f75686728` when its Notes start with `[r2]` and at `b39a524a2` otherwise. A property that parses
and has no consumer is not conformant.

| Class                 | Evidence required                                                                                     |
| --------------------- | ----------------------------------------------------------------------------------------------------- |
| `conformant`          | The implementing lines were read against the requirement and a named test or resvg case asserts it.   |
| `conformant-untested` | The implementing lines were read against the requirement. No test asserts it.                         |
| `partial`             | The row names what works and what does not, each with evidence.                                       |
| `divergent`           | The row cites the lines that produce the different behavior and, where one fits, a minimal example.   |
| `missing`             | The row cites the search that found no implementation, or the line that rejects the input.            |
| `not-applicable`      | The row states why a script-free XML renderer has no such requirement, and names the C++ counterpart. |
| `spec-ambiguity`      | The row quotes or paraphrases the conflicting or silent text and states what Donner does.             |
| `legacy`              | The row cites the specification text that removed the feature and the Donner code that keeps it.      |

**Independent re-read.** Every row that is not `conformant` was read a second time by a reader other
than its author, at revision `f75686728`, along with the `conformant` rows whose code changed; rows
rated high and a list of 40 named medium and low claims were also re-read at `b39a524a2`. Rows for
properties that do not exist were settled by a name search and the property table. A sample of
42 `conformant` rows from the first reading found 2 that were not conformant and 2 that named a test
that does not assert the behavior.

**Limits.**

- Nothing was executed. Every example outcome in this document and in the ledgers is derived from
  the cited lines.
- The sample puts the rate of `conformant` rows that are not actually conformant at about 5 percent
  (2 of 42), and the rate of rows whose named test does not assert the behavior at about 5 percent
  more. The 2,026 `conformant` total should be read with that error rate: outside the sample and the
  rows whose code changed, the class was read once.
- Test evidence is a named test read far enough to see what it asserts. For resvg cases it is the
  registration in `donner/svg/renderer/tests/resvg_test_suite.cc` (compared, thresholded,
  render-only or skipped), not an observed pass.
- Parts not read in depth, collected from the ledgers' "Unverified" sections:
  - Geode shader math for the blend, composite, color matrix, component transfer and displacement
    programs was not read line by line; Geode evidence for those rows is the dispatch and parameter
    code ([filters_core](../spec_audit/filters_core.md)). The independent re-read of the turbulence
    and lighting rows covered the CPU path only.
  - The JFIF document was not fetched, so the JPEG requirement rows are not backed by its text
    ([color_compositing](../spec_audit/color_compositing.md)).
  - The SMIL interval pseudo-code was not compared line by line with the timeline code, and the
    base-value and path-value animation sources were read at the function level only
    ([animation](../spec_audit/animation.md)).
  - The vendored CPU stroker's join and cap geometry was not traced
    ([painting_properties](../spec_audit/painting_properties.md)).
  - [text_layout](../spec_audit/text_layout.md) read only the SVG 2 text chapter; the dependent CSS
    text specifications are audited in
    [text_font_properties](../spec_audit/text_font_properties.md). The OpenType specification was
    used for table names only.
  - RFC 1952, RFC 3986, RFC 3987, RFC 7303 and the URL and Fetch standards were not fetched;
    statements that rely on them are marked ([xml_data_formats](../spec_audit/xml_data_formats.md)).
    HTML, DOM, WAI-ARIA and the accessibility mapping specifications other than SVG-AAM were not
    fetched ([structure](../spec_audit/structure.md),
    [interactivity_accessibility](../spec_audit/interactivity_accessibility.md)).
  - The `@import` loader beyond its entry point, the incremental source-edit path of the XML
    document, external-document URL resolution, and the Geode pattern-tile and clip-stack paths were
    not traced.
  - Browser behavior was not consulted. Where a ledger mentions what browsers do, it is marked as
    general knowledge.

## Specification Baseline

SVG 2 is read at <https://www.w3.org/TR/2026/CR-SVG2-20261006/>. Every dependent specification is
read at the latest version published under `/TR/`, which is the dated URL in the table, with one
exception: PNG was read at the Second Edition, the edition the CR cites, and a newer Third Edition
exists. The "Cited by the SVG 2 CR" column is filled only where a ledger records what the CR cites.

| Specification                                   | Level                       | Maturity and date                                              | Dated URL read                                                                                                                                                                                                                                                                                                                                   | Cited by the SVG 2 CR, as recorded                | Ledgers                                                                                                                                                                                       |
| ----------------------------------------------- | --------------------------- | -------------------------------------------------------------- | ------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------ | ------------------------------------------------- | --------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------- |
| SVG                                             | 2                           | CR Snapshot, 2026-10-06                                        | <https://www.w3.org/TR/2026/CR-SVG2-20261006/> (chapters conform, render, types, struct, styling, geometry, coords, paths, shapes, text, embedded, painting, pservers, interact, linking; appendices animate, access, mimereg, changes, refs; the element, attribute and property indexes; masking is a removal stub that points to CSS Masking) | baseline                                          | all                                                                                                                                                                                           |
| SVG Animations                                  | 2                           | Editor's Draft, 2026-11-10; no published TR                    | <https://w3c.github.io/svgwg/specs/animations/>                                                                                                                                                                                                                                                                                                  | the draft the CR indexes link to                  | [animation](../spec_audit/animation.md), [structure](../spec_audit/structure.md)                                                                                                              |
| SMIL Animation                                  | 1                           | REC, 2001-09-04                                                | <https://www.w3.org/TR/2001/REC-smil-animation-20010904/>                                                                                                                                                                                                                                                                                        | not recorded                                      | [animation](../spec_audit/animation.md)                                                                                                                                                       |
| CSS Syntax                                      | 3                           | CRD, 2026-10-01                                                | <https://www.w3.org/TR/2026/CRD-css-syntax-3-20261001/>                                                                                                                                                                                                                                                                                          | not recorded                                      | [css_syntax_values](../spec_audit/css_syntax_values.md)                                                                                                                                       |
| CSS Values and Units                            | 4                           | WD, 2024-03-12                                                 | <https://www.w3.org/TR/2024/WD-css-values-4-20240312/>                                                                                                                                                                                                                                                                                           | Level 3                                           | [css_syntax_values](../spec_audit/css_syntax_values.md)                                                                                                                                       |
| CSS Values and Units                            | 3                           | CRD, 2024-03-22 (status reference)                             | <https://www.w3.org/TR/2024/CRD-css-values-3-20240322/>                                                                                                                                                                                                                                                                                          | this level                                        | [css_syntax_values](../spec_audit/css_syntax_values.md)                                                                                                                                       |
| CSS Custom Properties                           | 1                           | CR Snapshot, 2022-06-16                                        | <https://www.w3.org/TR/2022/CR-css-variables-1-20220616/>                                                                                                                                                                                                                                                                                        | not recorded                                      | [css_syntax_values](../spec_audit/css_syntax_values.md)                                                                                                                                       |
| CSS Conditional Rules                           | 3                           | CRD, 2024-08-15                                                | <https://www.w3.org/TR/2024/CRD-css-conditional-3-20240815/>                                                                                                                                                                                                                                                                                     | `@media` required through CSS 2.1                 | [css_syntax_values](../spec_audit/css_syntax_values.md)                                                                                                                                       |
| Media Queries                                   | 4                           | CRD, 2026-02-19                                                | <https://www.w3.org/TR/2026/CRD-mediaqueries-4-20260219/>                                                                                                                                                                                                                                                                                        | not recorded                                      | [css_syntax_values](../spec_audit/css_syntax_values.md)                                                                                                                                       |
| CSS Namespaces                                  | 3                           | REC, 2014-03-20                                                | <https://www.w3.org/TR/2014/REC-css-namespaces-3-20140320/>                                                                                                                                                                                                                                                                                      | not recorded                                      | [css_syntax_values](../spec_audit/css_syntax_values.md)                                                                                                                                       |
| CSS Nesting                                     | 1                           | WD, 2026-01-22                                                 | <https://www.w3.org/TR/2026/WD-css-nesting-1-20260122/>                                                                                                                                                                                                                                                                                          | not recorded                                      | [css_syntax_values](../spec_audit/css_syntax_values.md)                                                                                                                                       |
| CSS Style Attributes                            | 1                           | REC, 2013-11-07                                                | <https://www.w3.org/TR/2013/REC-css-style-attr-20131107/>                                                                                                                                                                                                                                                                                        | not recorded                                      | [css_syntax_values](../spec_audit/css_syntax_values.md), [styling_properties](../spec_audit/styling_properties.md)                                                                            |
| CSS 2.1 (syntax section 4.1.3 only)             | 2.1                         | REC                                                            | <https://www.w3.org/TR/CSS2/syndata.html> (dated URL not confirmed)                                                                                                                                                                                                                                                                              | required CSS features                             | [styling_properties](../spec_audit/styling_properties.md)                                                                                                                                     |
| Selectors                                       | 4                           | WD, 2026-01-22                                                 | <https://www.w3.org/TR/2026/WD-selectors-4-20260122/>                                                                                                                                                                                                                                                                                            | not recorded                                      | [selectors_cascade](../spec_audit/selectors_cascade.md)                                                                                                                                       |
| Selectors                                       | 3                           | REC, 2018-11-06                                                | <https://www.w3.org/TR/2018/REC-selectors-3-20181106/>                                                                                                                                                                                                                                                                                           | not recorded                                      | [selectors_cascade](../spec_audit/selectors_cascade.md)                                                                                                                                       |
| CSS Cascading and Inheritance                   | 4                           | CR Snapshot, 2022-01-13                                        | <https://www.w3.org/TR/2022/CR-css-cascade-4-20220113/>                                                                                                                                                                                                                                                                                          | not recorded                                      | [selectors_cascade](../spec_audit/selectors_cascade.md), [styling_properties](../spec_audit/styling_properties.md)                                                                            |
| CSS Cascading and Inheritance                   | 5                           | CR Snapshot, 2022-01-13                                        | <https://www.w3.org/TR/2022/CR-css-cascade-5-20220113/>                                                                                                                                                                                                                                                                                          | not recorded                                      | [selectors_cascade](../spec_audit/selectors_cascade.md), [styling_properties](../spec_audit/styling_properties.md)                                                                            |
| CSS Cascading and Inheritance                   | 6                           | WD, 2024-09-06                                                 | <https://www.w3.org/TR/2024/WD-css-cascade-6-20240906/>                                                                                                                                                                                                                                                                                          | not recorded                                      | [selectors_cascade](../spec_audit/selectors_cascade.md)                                                                                                                                       |
| CSS Scoping                                     | 1                           | First Public WD, 2014-04-03                                    | <https://www.w3.org/TR/2014/WD-css-scoping-1-20140403/>                                                                                                                                                                                                                                                                                          | cited for `use` shadow trees                      | [selectors_cascade](../spec_audit/selectors_cascade.md)                                                                                                                                       |
| CSS Color                                       | 4                           | CRD, 2026-12-17                                                | <https://www.w3.org/TR/2026/CRD-css-color-4-20261217/>                                                                                                                                                                                                                                                                                           | CSS Color 3 is the normative reference            | [color_compositing](../spec_audit/color_compositing.md), [styling_properties](../spec_audit/styling_properties.md)                                                                            |
| CSS Color                                       | 5                           | WD, 2026-12-18                                                 | <https://www.w3.org/TR/2026/WD-css-color-5-20261218/>                                                                                                                                                                                                                                                                                            | not recorded                                      | [color_compositing](../spec_audit/color_compositing.md)                                                                                                                                       |
| Compositing and Blending                        | 1                           | CRD, 2024-03-21                                                | <https://www.w3.org/TR/2024/CRD-compositing-1-20240321/>                                                                                                                                                                                                                                                                                         | not recorded                                      | [color_compositing](../spec_audit/color_compositing.md), [styling_properties](../spec_audit/styling_properties.md)                                                                            |
| CSS Images                                      | 3                           | CRD, 2023-12-18                                                | <https://www.w3.org/TR/2023/CRD-css-images-3-20231218/>                                                                                                                                                                                                                                                                                          | not recorded                                      | [color_compositing](../spec_audit/color_compositing.md), [clipping_masking](../spec_audit/clipping_masking.md), [paint_servers_markers_images](../spec_audit/paint_servers_markers_images.md) |
| CSS Display                                     | 3                           | CRD, 2026-06-05                                                | <https://www.w3.org/TR/2026/CRD-css-display-3-20260605/>                                                                                                                                                                                                                                                                                         | not recorded                                      | [styling_properties](../spec_audit/styling_properties.md)                                                                                                                                     |
| CSS Display (`force-hidden` only)               | 4                           | WD, 2026-12-03                                                 | <https://www.w3.org/TR/2026/WD-css-display-4-20261203/>                                                                                                                                                                                                                                                                                          | not recorded                                      | [styling_properties](../spec_audit/styling_properties.md)                                                                                                                                     |
| CSS Overflow                                    | 3                           | WD, 2025-10-07                                                 | <https://www.w3.org/TR/2025/WD-css-overflow-3-20251007/>                                                                                                                                                                                                                                                                                         | not recorded                                      | [styling_properties](../spec_audit/styling_properties.md)                                                                                                                                     |
| CSS Will Change                                 | 1                           | CRD, 2022-05-05                                                | <https://www.w3.org/TR/2022/CRD-css-will-change-1-20220505/>                                                                                                                                                                                                                                                                                     | not recorded                                      | [styling_properties](../spec_audit/styling_properties.md)                                                                                                                                     |
| CSS Containment (one sentence)                  | 2                           | WD, 2022-09-17                                                 | <https://www.w3.org/TR/2022/WD-css-contain-2-20220917/>                                                                                                                                                                                                                                                                                          | not recorded                                      | [styling_properties](../spec_audit/styling_properties.md)                                                                                                                                     |
| CSS Transforms                                  | 1                           | CR, 2019-02-14                                                 | <https://www.w3.org/TR/2019/CR-css-transforms-1-20190214/>                                                                                                                                                                                                                                                                                       | not recorded                                      | [transforms_coordinates](../spec_audit/transforms_coordinates.md)                                                                                                                             |
| CSS Transforms                                  | 2                           | WD, 2021-11-09                                                 | <https://www.w3.org/TR/2021/WD-css-transforms-2-20211109/>                                                                                                                                                                                                                                                                                       | not recorded                                      | [transforms_coordinates](../spec_audit/transforms_coordinates.md)                                                                                                                             |
| Geometry Interfaces                             | 1                           | CRD, 2025-12-04                                                | <https://www.w3.org/TR/2025/CRD-geometry-1-20251204/>                                                                                                                                                                                                                                                                                            | not recorded                                      | [transforms_coordinates](../spec_audit/transforms_coordinates.md)                                                                                                                             |
| Filter Effects                                  | 1                           | WD, 2018-12-18 (latest published)                              | <https://www.w3.org/TR/2018/WD-filter-effects-1-20181218/>                                                                                                                                                                                                                                                                                       | the CR delegates the filter elements to it        | [filters_core](../spec_audit/filters_core.md), [filters_generators_lighting](../spec_audit/filters_generators_lighting.md)                                                                    |
| CSS Masking                                     | 1                           | CRD, 2021-08-05                                                | <https://www.w3.org/TR/2021/CRD-css-masking-1-20210805/>                                                                                                                                                                                                                                                                                         | the CR masking chapter points to it               | [clipping_masking](../spec_audit/clipping_masking.md), [styling_properties](../spec_audit/styling_properties.md)                                                                              |
| CSS Shapes (basic shapes, shape box)            | 1                           | CRD, 2025-06-12                                                | <https://www.w3.org/TR/2025/CRD-css-shapes-1-20250612/>                                                                                                                                                                                                                                                                                          | not recorded                                      | [clipping_masking](../spec_audit/clipping_masking.md)                                                                                                                                         |
| CSS Backgrounds and Borders (three value types) | 3                           | CRD, 2024-03-11                                                | <https://www.w3.org/TR/2024/CRD-css-backgrounds-3-20240311/>                                                                                                                                                                                                                                                                                     | not recorded                                      | [clipping_masking](../spec_audit/clipping_masking.md)                                                                                                                                         |
| CSS Fonts                                       | 4                           | WD, 2026-12-03                                                 | <https://www.w3.org/TR/2026/WD-css-fonts-4-20261203/>                                                                                                                                                                                                                                                                                            | not recorded                                      | [text_font_properties](../spec_audit/text_font_properties.md)                                                                                                                                 |
| CSS Text                                        | 3                           | CRD, 2026-08-14                                                | <https://www.w3.org/TR/2026/CRD-css-text-3-20260814/>                                                                                                                                                                                                                                                                                            | not recorded                                      | [text_font_properties](../spec_audit/text_font_properties.md)                                                                                                                                 |
| CSS Text (white-space longhands only)           | 4                           | WD, 2026-08-14                                                 | <https://www.w3.org/TR/2026/WD-css-text-4-20260814/>                                                                                                                                                                                                                                                                                             | named by the CR's UA style sheet                  | [text_font_properties](../spec_audit/text_font_properties.md)                                                                                                                                 |
| CSS Text Decoration                             | 3                           | CRD, 2022-05-05                                                | <https://www.w3.org/TR/2022/CRD-css-text-decor-3-20220505/>                                                                                                                                                                                                                                                                                      | not recorded                                      | [text_font_properties](../spec_audit/text_font_properties.md)                                                                                                                                 |
| CSS Writing Modes                               | 4                           | CR, 2019-07-30                                                 | <https://www.w3.org/TR/2019/CR-css-writing-modes-4-20190730/>                                                                                                                                                                                                                                                                                    | Level 3                                           | [text_font_properties](../spec_audit/text_font_properties.md)                                                                                                                                 |
| CSS Writing Modes                               | 3                           | REC, 2019-12-10                                                | <https://www.w3.org/TR/2019/REC-css-writing-modes-3-20191210/>                                                                                                                                                                                                                                                                                   | this level                                        | [text_font_properties](../spec_audit/text_font_properties.md)                                                                                                                                 |
| CSS Inline Layout                               | 3                           | WD, 2024-12-18                                                 | <https://www.w3.org/TR/2024/WD-css-inline-3-20241218/>                                                                                                                                                                                                                                                                                           | not recorded                                      | [text_font_properties](../spec_audit/text_font_properties.md)                                                                                                                                 |
| UAX #9, Unicode Bidirectional Algorithm         | Unicode 18.0.0, revision 52 | Unicode Standard Annex, 2026-09-01                             | <https://www.unicode.org/reports/tr9/tr9-52.html>                                                                                                                                                                                                                                                                                                | not recorded                                      | [text_font_properties](../spec_audit/text_font_properties.md)                                                                                                                                 |
| WOFF                                            | 1.0                         | REC, 2012-12-13                                                | <https://www.w3.org/TR/2012/REC-WOFF-20121213/>                                                                                                                                                                                                                                                                                                  | not recorded                                      | [text_font_properties](../spec_audit/text_font_properties.md)                                                                                                                                 |
| WOFF                                            | 2.0                         | REC, 2024-08-08                                                | <https://www.w3.org/TR/2024/REC-WOFF2-20240808/>                                                                                                                                                                                                                                                                                                 | not recorded                                      | [text_font_properties](../spec_audit/text_font_properties.md)                                                                                                                                 |
| OpenType (table names only)                     | 1.9.1                       | not a W3C TR                                                   | <https://learn.microsoft.com/en-us/typography/opentype/spec/>                                                                                                                                                                                                                                                                                    | not recorded                                      | [text_font_properties](../spec_audit/text_font_properties.md)                                                                                                                                 |
| CSS Basic User Interface (`cursor`)             | 4                           | WD, 2026-01-20                                                 | <https://www.w3.org/TR/2026/WD-css-ui-4-20260120/>                                                                                                                                                                                                                                                                                               | the CR no longer defines `cursor`                 | [interactivity_accessibility](../spec_audit/interactivity_accessibility.md)                                                                                                                   |
| SVG Accessibility API Mappings                  | 1.0                         | WD, 2026-12-16                                                 | <https://www.w3.org/TR/2026/WD-svg-aam-1.0-20261216/>                                                                                                                                                                                                                                                                                            | not recorded                                      | [interactivity_accessibility](../spec_audit/interactivity_accessibility.md)                                                                                                                   |
| Pointer Events (scope check only)               | 4                           | WD, 2026-10-08                                                 | <https://www.w3.org/TR/2026/WD-pointerevents4-20261008/>                                                                                                                                                                                                                                                                                         | not recorded                                      | [interactivity_accessibility](../spec_audit/interactivity_accessibility.md)                                                                                                                   |
| XML                                             | 1.0, Fifth Edition          | REC, 2008-11-26                                                | <https://www.w3.org/TR/2008/REC-xml-20081126/>                                                                                                                                                                                                                                                                                                   | not recorded                                      | [xml_data_formats](../spec_audit/xml_data_formats.md)                                                                                                                                         |
| Namespaces in XML                               | 1.0, Third Edition          | REC, 2009-12-08                                                | <https://www.w3.org/TR/2009/REC-xml-names-20091208/>                                                                                                                                                                                                                                                                                             | not recorded                                      | [xml_data_formats](../spec_audit/xml_data_formats.md)                                                                                                                                         |
| Associating Style Sheets with XML documents     | 1.0, Second Edition         | REC, 2010-10-28                                                | <https://www.w3.org/TR/2010/REC-xml-stylesheet-20101028/>                                                                                                                                                                                                                                                                                        | not recorded                                      | [xml_data_formats](../spec_audit/xml_data_formats.md), [styling_properties](../spec_audit/styling_properties.md)                                                                              |
| XML Base                                        | Second Edition              | REC, 2009-01-28                                                | <https://www.w3.org/TR/2009/REC-xmlbase-20090128/>                                                                                                                                                                                                                                                                                               | one sentence in the linking chapter               | [xml_data_formats](../spec_audit/xml_data_formats.md)                                                                                                                                         |
| xml:id                                          | 1.0                         | REC, 2005-09-09                                                | <https://www.w3.org/TR/2005/REC-xml-id-20050909/>                                                                                                                                                                                                                                                                                                | not mentioned by the CR                           | [xml_data_formats](../spec_audit/xml_data_formats.md)                                                                                                                                         |
| XLink                                           | 1.1                         | REC, 2010-05-06                                                | <https://www.w3.org/TR/2010/REC-xlink11-20100506/>                                                                                                                                                                                                                                                                                               | `xlink:href` and `xlink:title` kept as deprecated | [xml_data_formats](../spec_audit/xml_data_formats.md)                                                                                                                                         |
| RFC 2397, the data URL scheme                   | none                        | Proposed Standard                                              | <https://www.rfc-editor.org/rfc/rfc2397.txt>                                                                                                                                                                                                                                                                                                     | required by the conformance chapter               | [xml_data_formats](../spec_audit/xml_data_formats.md)                                                                                                                                         |
| PNG                                             | Second Edition              | REC, 2003-11-10; a newer Third Edition exists and was not read | <https://www.w3.org/TR/2003/REC-PNG-20031110/>                                                                                                                                                                                                                                                                                                   | this edition                                      | [color_compositing](../spec_audit/color_compositing.md)                                                                                                                                       |
| JPEG File Interchange Format                    | 1.02                        | not a W3C TR; not fetched                                      | <https://www.w3.org/Graphics/JPEG/jfif3.pdf>                                                                                                                                                                                                                                                                                                     | cited by the CR references                        | [color_compositing](../spec_audit/color_compositing.md)                                                                                                                                       |

Notes on the baseline:

- SVG Animations Level 2 has no published Technical Report. The Editor's Draft of 10 November 2026
  was read, it still contains editorial notes, and every row anchored to it carries draft status.
  Where it defers to SMIL Animation the Recommendation text was used.
- The latest published Filter Effects is the Working Draft of 18 December 2018.
- CSS Color 5, Selectors 4, CSS Values 4, CSS Fonts 4, CSS Nesting 1 and CSS Cascade 6 are Working
  Drafts. Rows against them describe a moving target and are rated accordingly.
- The CR's normative color reference is CSS Color 3, so modern color syntax is a gap against the
  latest published level, not against the CR.
- The block-contents divergence in CSS Syntax exists only against the Candidate Recommendation Draft
  of 1 October 2026; Donner matches the 2021 algorithm (`feat:css-syntax-3/consume-block-contents`
  in [css_syntax_values](../spec_audit/css_syntax_values.md)).

## Headline Findings

The first table has every non-conformant row rated high, with rows that describe one defect
collapsed into one line. The second has the medium rows that matter most. "Pinned" names an existing
test that asserts the non-conformant result and must change with the fix. Line numbers are at
revision `f75686728`.

### High impact

| Defect                                    | The specification requires                                                         | Donner does                                                                                                                                  | Minimal example                                               | Evidence                                                                                 | Pinned                                                                                                                             | Rows                                                                                                                                                                                                                                                                                                                                          |
| ----------------------------------------- | ---------------------------------------------------------------------------------- | -------------------------------------------------------------------------------------------------------------------------------------------- | ------------------------------------------------------------- | ---------------------------------------------------------------------------------------- | ---------------------------------------------------------------------------------------------------------------------------------- | --------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------- |
| Conditional rules are dropped             | Rules in `@media` apply while the query matches; SVG 2 lists `@media` as required. | `@media` and `@supports` blocks are discarded with a warning, including `@media all` and `@media screen`.                                    | `@media screen { rect { fill: green } }` styles nothing.      | `donner/css/parser/StylesheetParser.cc:594-605`                                          | `StylesheetParser.ConditionalRulesWarnAndPreserveFollowingRules`, `StylesheetParser.ConditionalBlocksDoNotRegisterNestedFontFaces` | `feat:css-conditional-3/at-media`, `feat:css-conditional-3/conditional-group-processing` in [css_syntax_values](../spec_audit/css_syntax_values.md); `feat:css-cascade-4/filtering` in [selectors_cascade](../spec_audit/selectors_cascade.md); `feat:svg2/styling-css-at-media` in [styling_properties](../spec_audit/styling_properties.md) |
| Generic font families resolve to one face | `serif`, `sans-serif`, `monospace`, `cursive` and `fantasy` map to distinct faces. | Without a host mapping, every generic falls through to the default or embedded sans-serif face. List walking and name matching are right.    | `font-family="monospace"` draws proportional sans-serif.      | `donner/svg/resources/FontManager.cc:1030-1103`                                          | none                                                                                                                               | `prop:font-family` in [text_font_properties](../spec_audit/text_font_properties.md), with the `val:font-family/*` rows (rated medium)                                                                                                                                                                                                         |
| `@font-face` supports a subset            | A face is defined by its descriptors.                                              | Family, `src` and the three matching descriptors exist; every other descriptor is ignored. The basic text backend never uses document faces. | `@font-face` with `unicode-range` applies to every character. | `donner/css/parser/StylesheetParser.cc:530-588`; `donner/svg/text/TextEngine.cc:256-263` | none                                                                                                                               | `feat:css-fonts-4/@font-face` in [text_font_properties](../spec_audit/text_font_properties.md)                                                                                                                                                                                                                                                |

### Medium impact, selected

| Defect                                                                   | The specification requires                                                                                      | Donner does                                                                                                                                                                  | Minimal example                                                                                   | Evidence                                                                                                                                            | Pinned                                                                                                                           | Rows                                                                                                                                                                                                                                                                                                                                                                                                                     |
| ------------------------------------------------------------------------ | --------------------------------------------------------------------------------------------------------------- | ---------------------------------------------------------------------------------------------------------------------------------------------------------------------------- | ------------------------------------------------------------------------------------------------- | --------------------------------------------------------------------------------------------------------------------------------------------------- | -------------------------------------------------------------------------------------------------------------------------------- | ------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------ |
| Required pseudo-classes invalidate the rule                              | SVG 2 requires `:link`, `:visited`, `:hover`, `:active`, `:focus`, `:lang()`.                                   | They are parse errors, so a selector list that contains one drops the whole rule. The built-in `:link, :visited { cursor: pointer }` rule is itself discarded.               | `a, a:hover { fill: blue }` styles nothing.                                                       | `donner/css/parser/SelectorParser.cc:619-622`; `donner/css/parser/StylesheetParser.cc:556-560`                                                      | `SelectorParser.Level4StrictPseudoClassArguments`                                                                                | `feat:selectors-4/link`, `feat:selectors-4/hover`, `feat:selectors-4/lang` in [selectors_cascade](../spec_audit/selectors_cascade.md); `feat:svg2/styling-css-pseudo-class-link` in [styling_properties](../spec_audit/styling_properties.md); `feat:svg2/interact-focus-pseudo-class`, `feat:svg2/interact-event-dynamic-pseudo-classes` in [interactivity_accessibility](../spec_audit/interactivity_accessibility.md) |
| `style` `media` attribute ignored                                        | The sheet applies only when its media query list matches.                                                       | The attribute is not parsed; a `media="print"` sheet applies.                                                                                                                | `<style media="print">`                                                                           | `donner/svg/components/style/StyleSystem.cc:141-153`                                                                                                | none                                                                                                                             | `attr:media@style` in [structure](../spec_audit/structure.md); `feat:svg2/styling-style-element-media` in [styling_properties](../spec_audit/styling_properties.md); `feat:mediaqueries-4/style-element-media-attribute` in [css_syntax_values](../spec_audit/css_syntax_values.md) (classed divergent)                                                                                                                  |
| External style sheets are not loaded                                     | `<?xml-stylesheet?>` and the HTML `link` element are required ways to attach a sheet.                           | The instruction parses and is discarded; `link` is an unknown element.                                                                                                       | `<?xml-stylesheet href="a.css"?>` styles nothing.                                                 | `donner/base/xml/XMLParser.cc:1857-1905`; no consumer                                                                                               | none                                                                                                                             | `feat:svg2/styling-css-xml-stylesheet-pi`, `feat:svg2/styling-link-element-stylesheet` in [styling_properties](../spec_audit/styling_properties.md); `feat:xml-stylesheet/pa-href` in [xml_data_formats](../spec_audit/xml_data_formats.md)                                                                                                                                                                              |
| Invalid presentation attribute is ignored                                | An attribute that fails to parse acts as the initial value and still takes part in the cascade.                 | The property stays unset and inherits.                                                                                                                                       | `<g fill="red"><rect fill="bogus"/></g>`: the CR gives black, Donner red.                         | `donner/svg/properties/PropertyParsing.h:126-160`                                                                                                   | `PropertyRegistry.ParsePresentationAttribute`, `StyleSystemTest.NegativeStrokeWidthPresentationAttributeFallsBackToInitialValue` | `feat:svg2/styling-presattr-invalid-value-initial` in [styling_properties](../spec_audit/styling_properties.md); `feat:svg2/painting-presentation-attribute-invalid-value` in [painting_properties](../spec_audit/painting_properties.md) (rated low)                                                                                                                                                                    |
| `viewBox` with surrounding white space is dropped                        | Attributes with CSS value syntax allow leading and trailing white space.                                        | The attribute is an error and is ignored, which changes the whole document scale.                                                                                            | `viewBox=" 0 0 100 100"`                                                                          | `donner/svg/parser/ViewBoxParser.cc:16-36`                                                                                                          | `ViewBoxParser.ExtraData`                                                                                                        | `feat:svg2/coords-viewbox-surrounding-whitespace` in [transforms_coordinates](../spec_audit/transforms_coordinates.md)                                                                                                                                                                                                                                                                                                   |
| `clip-rule` on the clipped element changes the clip                      | `clip-rule` applies only to graphics elements inside a `clipPath`.                                              | The referencing element's `clip-rule` is combined into every child that has none of its own.                                                                                 | `<rect clip-path="url(#c)" clip-rule="evenodd">` switches the children of `#c` to evenodd.        | `donner/svg/renderer/RendererDriver.cc:1543-1546`                                                                                                   | `RendererGeodeTest.ClipEditsReachTheNextFrameOfAWarmRenderer` | `prop:clip-rule`, `feat:css-masking-1/clip-rule-referencing-element-ignored` in [clipping_masking](../spec_audit/clipping_masking.md)                                                                                                                                                                                                                                                                                    |
| `objectBoundingBox` clip paths apply child transforms in the wrong order | The child transform applies in bounding-box units.                                                              | The bounding-box matrix is applied before the child's transform.                                                                                                             | A child `transform="translate(.5 0)"` moves 0.5 user units, not half the box width.               | `donner/svg/renderer/RendererDriver.cc:1517-1523`; `donner/svg/renderer/RendererTinySkia.cc:1741-1742`; `donner/svg/renderer/RendererGeode.cc:4518` | none                                                                                                                             | `val:clipPathUnits/objectBoundingBox` in [clipping_masking](../spec_audit/clipping_masking.md)                                                                                                                                                                                                                                                                                                                           |
| `display`, `opacity` and `filter` apply to `mask`                        | The three properties do not apply to the `mask` element.                                                        | `display="none"` on the `mask` hides the masked element; `opacity` and `filter` change the mask.                                                                             | `<mask display="none">`                                                                           | `donner/svg/renderer/RenderingContext.cc:526-528`, `:695-719`                                                                                       | none                                                                                                                             | `feat:css-masking-1/mask-display-opacity-filter-not-applied` in [clipping_masking](../spec_audit/clipping_masking.md)                                                                                                                                                                                                                                                                                                    |
| CSS `mask` applies one reference                                         | `mask` is a shorthand over layered longhands with image sources.                                                | Only the first `none` or `url()` of the value is applied. The rest of a valid layer list is accepted and not rendered; no longhand is registered.                            | `mask: url(#m) alpha` uses the element's own `mask-type`.                                         | `donner/svg/properties/PropertyRegistry.cc:1537-1543`, `:3340-3348`                                                                                 | `PropertyRegistry.MaskKeepsTheFirstReferenceOfAValidLayerList`                                                                   | `prop:mask`, `prop:mask-image`, `val:mask-image/<image>` in [clipping_masking](../spec_audit/clipping_masking.md)                                                                                                                                                                                                                                                                                                        |
| Hit testing ignores clips and treats text as one box                     | Clipped-away area must not capture events; text is hit per character cell.                                      | Hit geometry never reads the clip path. Text hits on one ink box for the whole `text` root, so a `tspan` or an `a` inside text is never the target.                          | A shape clipped to a small region captures hits over its full geometry.                           | `donner/svg/renderer/RenderingContext.cc:3236-3272`, `:2858-2880`                                                                                   | `TextPathHitTestUsesTransformedGlyphBounds` (text)                                                                               | `feat:svg2/interact-hit-clip-path`, `feat:svg2/interact-hit-text-character-cells` in [interactivity_accessibility](../spec_audit/interactivity_accessibility.md)                                                                                                                                                                                                                                                         |
| Markers scale on a non-scaling stroke                                    | A marker in `strokeWidth` units follows the used stroke width.                                                  | The marker code does not read `vector-effect` and always applies the shape transform.                                                                                        | `<g transform="scale(4)"><path vector-effect="non-scaling-stroke" marker-end="url(#m)" .../></g>` | `donner/svg/renderer/RendererDriver.cc:6674-6691`                                                                                                   | none                                                                                                                             | `feat:svg2/painting-vector-effect-markers` in [painting_properties](../spec_audit/painting_properties.md)                                                                                                                                                                                                                                                                                                                |
| `transform-box` missing                                                  | `fill-box` selects the object bounding box as the reference box.                                                | The property is not registered.                                                                                                                                              | `transform-box: fill-box; transform-origin: center`                                               | no match for `transform-box` in `donner/svg/properties/PropertyRegistry.cc`                                                                         | none                                                                                                                             | `prop:transform-box`, `val:transform-box/fill-box` in [transforms_coordinates](../spec_audit/transforms_coordinates.md)                                                                                                                                                                                                                                                                                                  |
| Font-relative units use default metrics in some consumers                | `em` and `rem` resolve against the computed font size.                                                          | Right for shapes, sized elements, strokes, clip shapes and text. Markers, mask and filter regions, filter primitive subregions, gradients and pattern tiles use a 16px font. | `<marker markerWidth="1em">` under `font-size="32"`                                               | `donner/base/RelativeLengthMetrics.h:128-197`                                                                                                       | none                                                                                                                             | `feat:css-values-4/unit-em`, `feat:css-values-4/unit-rem` in [css_syntax_values](../spec_audit/css_syntax_values.md)                                                                                                                                                                                                                                                                                                     |
| Positioning lists honored in wrapped text                                | In auto-wrapped text `x`, `y`, `dx`, `dy`, `rotate` are ignored except for the initial position.                | Later `x` or `y` restart the line, `dx` accumulates, `rotate` applies.                                                                                                       | Content with per-line `x`/`y` fallbacks plus `inline-size` is not reflowed.                       | `donner/svg/text/TextEngine.cc:3457-3473`, `:3539-3554`, `:3678-3687`, `:8232-8240`                                                                 | `WrappedExplicitPositionStartsIndependentAnchorChunk`, `WrappedRelativeInlineShiftSurvivesFollowingLines`                        | `feat:svg2/text-list-ignored-in-auto-wrap` in [text_layout](../spec_audit/text_layout.md)                                                                                                                                                                                                                                                                                                                                |
| Bidi reordering skips some layouts                                       | UAX #9 applies to all SVG text.                                                                                 | Text with `inline-size`, preformatted text with a newline or tab, vertical text with an upright span or `textLength`, and flat siblings of a `textPath` are not reordered.   | Mixed-direction text with `inline-size` set is not reordered across runs.                         | `donner/svg/text/TextEngine.cc:5195-5232`, `:5105-5116`                                                                                             | `TextEngineTest.BidiNormalInlineSizeKeepsTheExistingSimpleShapingScope`, `RtlPreservedNewlineKeepsHebrewLinesInSourceOrder`      | `feat:svg2/text-bidi-scope-all-layouts` in [text_layout](../spec_audit/text_layout.md); `feat:uax9/application-scope`, `prop:direction`, `val:direction/rtl` in [text_font_properties](../spec_audit/text_font_properties.md)                                                                                                                                                                                            |
| Lines break only after spaces                                            | The CR wraps text by the CSS Text line breaking rules.                                                          | Soft breaks occur only after spaces.                                                                                                                                         | Japanese text with `inline-size` wraps only at emergency breaks.                                  | `donner/svg/text/TextEngine.cc:3617-3643`                                                                                                           | none                                                                                                                             | `feat:svg2/text-wrap-css-line-breaking` in [text_layout](../spec_audit/text_layout.md); `feat:css-text-3/line-breaking-uax14` in [text_font_properties](../spec_audit/text_font_properties.md)                                                                                                                                                                                                                           |
| Unprefixed type selectors miss a prefixed document                       | With no default `@namespace`, `rect` matches `rect` in any namespace.                                           | The prefix text is compared instead of the namespace.                                                                                                                        | `rect {}` does not match `<svg:rect>`.                                                            | `donner/css/selectors/TypeSelector.h:85-90`                                                                                                         | `SelectorTests.TypeMatch`                                                                                                        | `feat:selectors-4/default-namespace-unprefixed-type-selector` in [selectors_cascade](../spec_audit/selectors_cascade.md)                                                                                                                                                                                                                                                                                                 |
| Filters over a structural limit hide the element                         | The specification sets no limit.                                                                                | Above 32 primitives, 16 merge inputs, 1,024 table values or kernel order 64 the computed filter is removed and the element is not rendered.                                  | A filter with 33 primitives.                                                                      | `donner/svg/components/filter/FilterGraph.h:64-123`; `donner/svg/components/filter/FilterSystem.cc:934-946`                                         | `FilterSystemTest.FilterOverPrimitiveLimitIsRejectedWithoutTruncation`                                                           | `feat:filter-effects-1/implementation-limits` in [filters_core](../spec_audit/filters_core.md); `feat:filter-effects-1/error-resource-limits` in [filters_generators_lighting](../spec_audit/filters_generators_lighting.md)                                                                                                                                                                                             |
| CSS Color 4 functions are rejected                                       | `oklab()`, `oklch()` and `color()` are colors. The CR itself requires only CSS Color 3.                         | The declaration is dropped.                                                                                                                                                  | `fill: oklch(60% 0.15 30)` leaves the fallback paint.                                             | `donner/css/parser/ColorParser.cc:211-231`, `:604-607`                                                                                              | `ColorParser` test `FunctionNotImplemented` (`color()`)                                                                          | `val:color/oklab()`, `val:color/oklch()`, `val:color/color()` in [color_compositing](../spec_audit/color_compositing.md)                                                                                                                                                                                                                                                                                                 |
| XLink matched by prefix text                                             | The legacy attribute is `href` in the XLink namespace under any prefix.                                         | `xl:href` bound to XLink is ignored; `xlink:href` with the prefix unbound is honored.                                                                                        | `<use xl:href="#a" xmlns:xl="http://www.w3.org/1999/xlink">`                                      | `donner/svg/parser/SVGParser.cc:575-589`                                                                                                            | `SVGParser` test `XLinkAttributeUnderAnotherPrefixWarnsThatItIsNotInterpreted`                                                   | `feat:xml-names/xlink-namespace-matching` in [xml_data_formats](../spec_audit/xml_data_formats.md)                                                                                                                                                                                                                                                                                                                       |
| Well-formedness errors are accepted silently                             | A document that is not well formed is a fatal error.                                                            | Duplicate attributes, undeclared entities, `<` in attribute values and similar errors parse without a warning.                                                               | `<rect fill="red" fill="blue"/>`                                                                  | `donner/base/xml/XMLParser.cc:2118-2152`, `:1178-1195`                                                                                              | see the rows                                                                                                                     | `feat:xml/error-recovery-policy` in [xml_data_formats](../spec_audit/xml_data_formats.md)                                                                                                                                                                                                                                                                                                                                |
| Nested rule swallows the next declaration                                | Under the 2026 CSS Syntax text a failed declaration is retried as a nested rule and later declarations survive. | The nested rule and the following declaration are discarded together. This conforms to the 2021 text.                                                                        | `a { b { fill: red } stroke: blue; }` loses `stroke: blue`.                                       | `donner/css/parser/DeclarationListParser.cc:90-143`, `:294-339`                                                                                     | `DeclarationListParser.InvalidTokens`                                                                                            | `feat:css-syntax-3/consume-block-contents`, `feat:css-nesting-1/nested-style-rules` in [css_syntax_values](../spec_audit/css_syntax_values.md)                                                                                                                                                                                                                                                                           |

## Findings by Area

One subsection per ledger. Each gives the class counts, what is solid, and the notable gaps. The
tables are a selection: every high row, the medium rows that matter most, and low rows that are
cheap and visible. The medium rows not cited here, most of them in the text and font ledger, are in
the ledgers. Keys in a subsection belong to that subsection's ledger unless a link says otherwise.
The ledger has every row with its anchor, evidence and tests.

### Document structure

Ledger: [structure](../spec_audit/structure.md). 214 rows: 95 `conformant`, 16
`conformant-untested`, 38 `partial`, 6 `divergent`, 16 `missing`, 39 `not-applicable`, 3
`spec-ambiguity`, 1 `legacy`.

Donner has an element type for all 63 elements in the CR element index; `view` is parsed but no
fragment applies it, and `script` is deliberately inert. The `use` shadow tree (18 of 28 feature
rows conformant with tests), `symbol` sizing, `switch` with `systemLanguage`, nested `svg`
viewports, several `style` elements in document order, `title`, `desc` and `metadata` retention, and
the error rule for attribute and reference errors are solid.

| Key                                                                                                          | Class              | Impact | Size   | Gap                                                                                                                                                                                                    |
| ------------------------------------------------------------------------------------------------------------ | ------------------ | ------ | ------ | ------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------ |
| `feat:svg2/xml-stylesheet-processing-instruction`                                                            | partial            | low    | M      | The instruction parses and the document renders, but the external sheet it names is not applied. Rated medium in [styling_properties](../spec_audit/styling_properties.md).                            |
| `attr:media@style`                                                                                           | missing            | medium | S      | `media` is not parsed; print-only sheets apply.                                                                                                                                                        |
| `el:foreignObject`                                                                                           | partial            | medium | L      | Element type with geometry and an object bounding box; its children are kept and not rendered, which the CR allows. A host can bind a CPU frame, or on Geode a host texture, that fills the rectangle. |
| `feat:svg2/fragment-bare-name-view`, `feat:svg2/fragment-svgview`, `feat:svg2/fragment-media-spatial`        | missing            | low    | S to M | The `view` element is parsed, but no fragment applies it, there are no `svgView()` or media fragments, and no API renders a document at a view.                                                        |
| `feat:svg2/style-child-element-error`                                                                        | divergent          | low    | S      | An element child inside `style` makes the whole file unloadable.                                                                                                                                       |
| `feat:svg2/symbol-refxy-placement`, `feat:svg2/symbol-transform`                                             | divergent          | low    | S      | `refX`/`refY` are wrong when the `viewBox` origin is not 0 or alignment adds an offset, and are ignored without a `viewBox`; `transform` on `symbol` is ignored (SVG 1.1 behavior).                    |
| `feat:svg2/referencing-mode-image`, `feat:svg2/processing-mode-static`, `feat:svg2/processing-mode-animated` | divergent, missing | low    | S to M | Sub-documents always use secure static mode; there is no static or animated mode that allows external resources.                                                                                       |
| `feat:svg2/use-negative-width-height-ignored`                                                                | divergent          | low    | S      | A negative size on `use` hides the instance instead of being ignored.                                                                                                                                  |
| `feat:svg2/lang-xml-lang-precedence`, `feat:svg2/conditional-animation-elements`                             | partial, missing   | low    | S      | `xml:lang` reaches text shaping, but `lang` alone has no effect; conditional attributes on animation elements are not evaluated.                                                                       |

### Basic shapes, paths and geometry properties

Ledger: [shapes_paths](../spec_audit/shapes_paths.md). 156 rows: 123 `conformant`, 12
`conformant-untested`, 13 `partial`, 3 `divergent`, 2 `not-applicable`, 3 `spec-ambiguity`.

This is one of the most conformant areas and has no high or medium row. All 20 path command rows,
the path grammar and error handling, arc out-of-range handling, the equivalent paths of the basic
shapes, `pathLength` including zero, math functions in the geometry properties, and the
non-rendering conditions are conformant with tests.

| Key                                            | Class              | Impact | Size | Gap                                                                                                                                    |
| ---------------------------------------------- | ------------------ | ------ | ---- | -------------------------------------------------------------------------------------------------------------------------------------- |
| `val:width/auto`, `val:height/auto`            | partial            | low    | S    | The `auto` keyword works in CSS declarations; as an XML attribute value it is rejected.                                                |
| `prop:path-length`, `val:path-length/<length>` | partial, divergent | low    | S    | The property takes the unitless number of the attribute and rejects `100px`, the form its grammar defines; `animateMotion` ignores it. |
| `feat:svg2/points-error-renders-prefix`        | divergent          | low    | S    | The `x,y,,x,y` form of `points` loses the valid prefix.                                                                                |
| `feat:svg2/path-closepath-repeated`            | divergent          | low    | S    | Repeated closepath; observable only through markers or caps.                                                                           |
| `prop:r`, `prop:d`                             | partial            | low    | S    | A negative `r` is stored instead of being invalid; the attribute value `d="none"` goes to the path data parser and warns.              |

### Text layout

Ledger: [text_layout](../spec_audit/text_layout.md). 185 rows: 116 `conformant`, 7
`conformant-untested`, 27 `partial`, 8 `divergent`, 8 `missing`, 8 `not-applicable`, 3
`spec-ambiguity`, 8 `legacy`.

Per-character positioning lists, the layout algorithm (22 of 28 rows conformant), `textLength`, text
on a path with `startOffset`, `side`, `method` and `path`, vertical text, and glyph-cell bounding
boxes are solid on both text backends. There is no high row. The gaps are the remaining bidi scope
and the rules for wrapped text.

| Key                                                   | Class     | Impact | Size | Gap                                                                                                                                                                                                               |
| ----------------------------------------------------- | --------- | ------ | ---- | ----------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------- |
| `feat:svg2/text-bidi-scope-all-layouts`               | partial   | medium | L    | Text on a path and plain vertical text are reordered. Text with `inline-size`, preformatted text with a newline or tab, vertical text with an upright span or `textLength`, and text beside a `textPath` are not. |
| `feat:svg2/text-list-ignored-in-auto-wrap`            | divergent | medium | M    | Positioning lists are honored inside auto-wrapped text.                                                                                                                                                           |
| `prop:line-height`                                    | partial   | low    | M    | Line advance uses the value of the `text` element; a larger `line-height` on a `tspan` does not grow its line.                                                                                                    |
| `prop:direction`                                      | partial   | medium | M    | No right-to-left progression or anchoring on a path, and no right-to-left base in vertical text.                                                                                                                  |
| `feat:svg2/text-wrap-css-line-breaking`               | partial   | medium | L    | Soft breaks only after spaces.                                                                                                                                                                                    |
| `feat:svg2/text-font-fallback`                        | partial   | medium | M    | The basic backend replaces document fonts with the built-in face.                                                                                                                                                 |
| `prop:text-overflow`                                  | missing   | low    | M    | Not implemented.                                                                                                                                                                                                  |
| `feat:svg2/text-algo-textlength-not-with-inline-size` | divergent | low    | S    | `textLength` is still applied with `inline-size` when the text fits on one line.                                                                                                                                  |
| `feat:svg2/text-list-invalid-attribute-empty-list`    | divergent | low    | S    | The parse path and the DOM mutation path disagree on an invalid positioning list.                                                                                                                                 |
| `el:textPath`                                         | partial   | low    | S    | `text > a > textPath` is hidden although `a` is transparent to the content model.                                                                                                                                 |
| `feat:svg2/text-render-chunk-fill-stroke-as-one`      | partial   | low    | S    | An earlier span's stroke paints before a later span's fill within one chunk.                                                                                                                                      |
| `feat:svg2/text-ligature-not-across-text-nodes`       | divergent | low    | S    | HarfBuzz backend: an optional ligature such as `fi` forms across the boundary of two compatible `tspan` elements.                                                                                                 |

### Paint servers, markers and images

Ledger: [paint_servers_markers_images](../spec_audit/paint_servers_markers_images.md). 199 rows: 143
`conformant`, 12 `conformant-untested`, 24 `partial`, 6 `divergent`, 7 `missing`, 4
`not-applicable`, 2 `spec-ambiguity`, 1 `legacy`.

Gradient geometry and units, templates through `href` including their transforms, the radial focal
rules including the SVG 2 cone, stop rules, pattern tiling (13 of 19 rows conformant), marker
placement and orientation (20 of 29), raster images, and the sizing of SVG images are solid on both
renderers. There is no high or medium row.

| Key                                                                                                                      | Class              | Impact | Size   | Gap                                                                                                                                                                                                        |
| ------------------------------------------------------------------------------------------------------------------------ | ------------------ | ------ | ------ | ---------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------- |
| `attr:href@linearGradient`, `attr:href@radialGradient`, `attr:href@pattern`                                              | partial            | low    | S to M | Same-document targets only; the members of a gradient reference cycle still inherit from each other; a derived pattern combines `viewBox` and `preserveAspectRatio` wrongly when it sets only one of them. |
| `feat:svg2/marker-units-strokeWidth-scale`                                                                               | partial            | low    | S      | Markers on a shape with `non-scaling-stroke` still scale with the element transform. Rated medium in [painting_properties](../spec_audit/painting_properties.md).                                          |
| `feat:svg2/marker-orient-closed-subpath`                                                                                 | divergent          | low    | S      | Orientation at the closing vertex follows the resvg references, not the literal CR sentence.                                                                                                               |
| `feat:svg2/image-overflow`, `feat:svg2/image-svg-root-preserveAspectRatio-ignored`, `feat:svg2/image-fragment-only-href` | divergent          | low    | S to M | `overflow` is ignored on `image`; the embedded root's `preserveAspectRatio` is honored; a fragment-only `href` is not resolved.                                                                            |
| `feat:svg2/image-object-fit-position`, `feat:svg2/image-media-fragments`                                                 | missing            | low    | M to L | No `object-fit`, `object-position` or media fragments.                                                                                                                                                     |
| `feat:svg2/gradient-color-interpolation-property`                                                                        | missing            | low    | M      | Gradients always interpolate in sRGB.                                                                                                                                                                      |
| `feat:svg2/stop-zero-stops`, `feat:svg2/gradient-zero-size-bbox`                                                         | partial            | low    | S      | The fallback color is painted for a valid but unusable reference.                                                                                                                                          |
| `feat:svg2/pattern-attributes-not-css`, `feat:svg2/pserver-referencable-when-display-none`                               | divergent, partial | low    | S      | A style sheet `width` or `height` changes a pattern tile; `display="none"` on the pattern element itself suppresses it.                                                                                    |

### Clipping and masking

Ledger: [clipping_masking](../spec_audit/clipping_masking.md). 192 rows: 80 `conformant`, 2
`conformant-untested`, 18 `partial`, 7 `divergent`, 76 `missing`, 5 `not-applicable`, 4
`spec-ambiguity`.

`clipPath` with `clipPathUnits`, nested clip paths, basic-shape `clip-path` functions, `mask` with
`maskUnits`, `maskContentUnits` and `mask-type`, and the overflow rules are conformant against the
resvg cases on both renderers. 65 of the 76 `missing` rows are the CSS `mask` longhands (43) and
`mask-border` (22), which no SVG content needs while only `mask` element references exist.

| Key                                                                                                                                                                        | Class            | Impact | Size    | Gap                                                                                                                                 |
| -------------------------------------------------------------------------------------------------------------------------------------------------------------------------- | ---------------- | ------ | ------- | ----------------------------------------------------------------------------------------------------------------------------------- |
| `prop:clip-rule`, `feat:css-masking-1/clip-rule-referencing-element-ignored`                                                                                               | divergent        | medium | S       | `clip-rule` on the referencing element changes the clip.                                                                            |
| `val:clipPathUnits/objectBoundingBox`                                                                                                                                      | divergent        | medium | S       | Child transforms apply in the wrong order.                                                                                          |
| `feat:css-masking-1/mask-display-opacity-filter-not-applied`                                                                                                               | divergent        | medium | S       | `display`, `opacity` and `filter` on the `mask` element take effect.                                                                |
| `prop:mask`, `val:mask/<mask-layer> full grammar`, `prop:mask-image`, `val:mask-image/<image>`, `val:mask-image/<mask-source>`, `feat:css-masking-1/mask-image-css-images` | partial, missing | medium | M to XL | The first reference of a layer list is applied and the rest of a valid list is accepted and ignored; no longhands or image sources. |
| `prop:clip-path`, `val:clip-path/<geometry-box> alone`                                                                                                                     | partial, missing | medium | S to M  | A box keyword alone, `rect()`, `xywh()`, `shape()` and rounded polygons are missing.                                                |
| `feat:css-masking-1/clip-pointer-events`                                                                                                                                   | missing          | medium | M       | Clipped-away regions still receive hits.                                                                                            |
| `prop:clip`, `feat:svg2-render/stacking-context-clip-property`                                                                                                             | missing          | low    | S       | The legacy `clip` property, which CSS Masking still requires.                                                                       |
| `feat:css-masking-1/clip-path-on-clippath-child`                                                                                                                           | partial          | low    | M       | A `text` child of `clipPath` with its own `clip-path` contributes nothing.                                                          |
| `feat:css-masking-1/clippath-use-direct-reference`                                                                                                                         | partial          | low    | S       | Visibility is checked on the `use`, not on the referenced element.                                                                  |
| `feat:css-masking-1/invalid-mask-reference`, `val:clip-path/stroke-box`                                                                                                    | divergent        | low    | S       | Both follow the resvg references and browsers against the letter of the text; see the ambiguity section.                            |

### Filter Effects: filter element, properties and the first primitives

Ledger: [filters_core](../spec_audit/filters_core.md). 212 rows: 157 `conformant`, 20
`conformant-untested`, 17 `partial`, 5 `divergent`, 4 `missing`, 4 `not-applicable`, 4
`spec-ambiguity`, 1 `legacy`.

The `filter` element, filter region and subregions, input and result routing including
`BackgroundImage`, `FillPaint` and `StrokePaint`, `color-interpolation-filters`, every shorthand
filter function, and `feBlend` through `feDropShadow` are implemented on both renderers; 157 rows
are conformant with tests. Nine `feBlend` modes have a parse test and no render test, and are
conformant by reading only: `val:mode/overlay`, `val:mode/color-dodge`, `val:mode/hard-light`,
`val:mode/soft-light`, `val:mode/difference`, `val:mode/exclusion`, `val:mode/saturation`,
`val:mode/color` and `val:mode/luminosity`.

| Key                                                                       | Class     | Impact      | Size   | Gap                                                                                                                                                                               |
| ------------------------------------------------------------------------- | --------- | ----------- | ------ | --------------------------------------------------------------------------------------------------------------------------------------------------------------------------------- |
| `feat:filter-effects-1/implementation-limits`                             | divergent | medium      | S      | Exceeding a count limit hides the filtered element. Over the work or memory budget the CPU renderer omits the filter, and Geode first retries it in tiles or on a reduced raster. |
| `el:feConvolveMatrix`, `feat:filter-effects-1/operating-coordinate-space` | partial   | medium, low | S to M | `kernelUnitLength` is missing, so the result depends on the resolution; edge modes use the raster edge.                                                                           |
| `val:divisor/zero-uses-default`                                           | divergent | low         | S      | `divisor="0"` gives transparent black instead of the default divisor.                                                                                                             |
| `attr:kernelMatrix@feConvolveMatrix`                                      | divergent | low         | S      | A wrong value count gives transparent black; the TR carries an open issue on this rule and the resvg references render nothing.                                                   |
| `feat:filter-effects-1/feDisplacementMap-color-space`                     | divergent | low         | S      | `in` is converted to the primitive color space; only `in2` should be read that way.                                                                                               |
| `prop:color-interpolation-filters`, `prop:filter`                         | partial   | low         | S      | The attribute on `filter` does not enter the cascade; the `filter` list parser skips commas.                                                                                      |
| `feat:filter-effects-1/subregion-negative-or-zero-size`                   | partial   | low         | S      | The CPU renderer turns a negative primitive subregion into a positive one; see the disagreement table.                                                                            |

### Filter Effects: generators, lighting and the remaining primitives

Ledger: [filters_generators_lighting](../spec_audit/filters_generators_lighting.md). 151 rows: 101
`conformant`, 18 `partial`, 15 `divergent`, 7 `missing`, 2 `not-applicable`, 6 `spec-ambiguity`, 2
`legacy`.

`feFlood`, `feGaussianBlur`, `feImage`, `feMerge`, `feMorphology`, `feOffset`, `feTile`,
`feTurbulence` with stitching, both lighting primitives and the three light sources are implemented
on both renderers, and every conformant row has a test. The 15 divergent rows are concentrated in
the turbulence seed, gradient and octave rules, the lighting border kernels and the resource limits.
The ledger has its own table of the four places where the two renderers differ.

| Key                                                                                                            | Class     | Impact | Size | Gap                                                                                                                                                                           |
| -------------------------------------------------------------------------------------------------------------- | --------- | ------ | ---- | ----------------------------------------------------------------------------------------------------------------------------------------------------------------------------- |
| `feat:filter-effects-1/error-resource-limits`                                                                  | divergent | medium | S    | Over a limit the filtered element is not rendered.                                                                                                                            |
| `feat:filter-effects-1/turbulence-seed-setup`                                                                  | divergent | low    | S    | A seed between 0 and 1 degenerates the generator into a regular pattern.                                                                                                      |
| `feat:filter-effects-1/turbulence-gradient-setup`                                                              | divergent | low    | S    | Follows the SVG 1.1 form of the gradient setup, as the resvg references do; the 2018 text adds a rejection step. Decision needed.                                             |
| `val:numOctaves/zero`, `val:numOctaves/non-integer`, `val:numOctaves/large`                                    | divergent | low    | S    | Zero octaves of fractal noise differ per renderer; `2.5` renders 2 octaves; more than 16 octaves drops the element.                                                           |
| `feat:filter-effects-1/lighting-surface-normal-edges`, `feat:filter-effects-1/lighting-surface-normal-corners` | divergent | low    | S    | Border normals use the wrong factors, and the two renderers define the border differently.                                                                                    |
| `feat:filter-effects-1/gaussian-blur-default-subregion`                                                        | divergent | low    | S    | The default subregion of a blur is expanded beyond the rule.                                                                                                                  |
| `val:feTile/input-subregion`                                                                                   | partial   | low    | S    | Without rotation or skew the tile snaps to whole device pixels, so a fractional tile size changes the period; the renderers differ for a tile that starts outside the raster. |

### Animation

Ledger: [animation](../spec_audit/animation.md). 145 rows: 101 `conformant`, 7
`conformant-untested`, 20 `partial`, 2 `divergent`, 8 `missing`, 6 `not-applicable`, 1
`spec-ambiguity`.

Timing (`begin` and `end` forms, clock values, `min`, `max`, repeat), `calcMode`, additive and
cumulative behavior, the `from`, `to`, `by`, `values` combinations, `animateTransform` and
`animateMotion` are implemented with unit tests; 101 of 145 rows are conformant. 148 of the 156
attribute index rows marked animatable are wired. There is no high row.

| Key                                                                                                                                    | Class              | Impact | Size   | Gap                                                                                                                                                                                          |
| -------------------------------------------------------------------------------------------------------------------------------------- | ------------------ | ------ | ------ | -------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------- |
| `attr:attributeName@animate, animateTransform, set`, `val:attributeName/css-property`, `feat:svg-animations/css-property-vs-attribute` | partial            | medium | M      | Only presentation attribute names are reachable as properties, so CSS-only properties such as `mix-blend-mode` cannot be animated; prefixes are not resolved through namespace declarations. |
| `val:attributeName/xml-attribute`                                                                                                      | partial            | medium | M      | Eight animatable attributes have no applier; the ledger's sub-table lists them.                                                                                                              |
| `attr:dur@animate, animateMotion, animateTransform, set`                                                                               | divergent          | low    | S      | A zero or negative `dur` is stored instead of being ignored.                                                                                                                                 |
| `feat:svg-animations/animateMotion-target-elements`, `el:mpath`                                                                        | divergent, partial | low    | S      | Motion on an unsupported target writes an override; `mpath` references to basic shapes are rejected.                                                                                         |
| `feat:svg-animations/timing-events`, `feat:svg-animations/conditional-processing`                                                      | partial, missing   | low    | S to M | Begin, end and repeat boundaries are not fed back as events; conditional attributes on animation elements are ignored.                                                                       |
| `feat:svg-animations/interval-computation`, `feat:svg-animations/sandwich-priority-order`                                              | partial            | low    | S to M | The no-interval case and the syncbase tie-break are not implemented.                                                                                                                         |
| `feat:svg-animations/host-begin-end-control`                                                                                           | partial            | low    | S      | Ending an animation that is not active at the current time is rejected instead of scheduling an end.                                                                                         |

### Interactivity and accessibility

Ledger: [interactivity_accessibility](../spec_audit/interactivity_accessibility.md). 233 rows: 58
`conformant`, 6 `conformant-untested`, 69 `partial`, 9 `divergent`, 22 `missing`, 68
`not-applicable`, 1 `spec-ambiguity`.

The `pointer-events` keyword set for filled and stroked shapes, raster image hits, the `cursor`
value set (37 rows conformant), and hit testing through `use` instances are implemented with tests.
The 49 `partial` rows for `role` and `aria-*` record that the attributes are retained with no
accessibility tree; the 60 event handler attributes are not applicable without a script engine.

| Key                                                                                        | Class     | Impact | Size   | Gap                                                                                                                 |
| ------------------------------------------------------------------------------------------ | --------- | ------ | ------ | ------------------------------------------------------------------------------------------------------------------- |
| `feat:svg2/interact-hit-clip-path`                                                         | divergent | medium | M      | Clipped-away area captures hits.                                                                                    |
| `feat:svg2/interact-hit-text-character-cells`                                              | divergent | medium | M      | Text is hit on one ink box for the whole `text` root; `tspan`, `textPath` and `a` inside text are never the target. |
| `feat:svg2/interact-focus-pseudo-class`, `feat:svg2/interact-event-dynamic-pseudo-classes` | missing   | medium | M      | No focus, hover or active state; rules that use those pseudo-classes are dropped.                                   |
| `prop:pointer-events`                                                                      | partial   | medium | M      | The keywords select the right tests, but the hit regions are wrong for text, clipped content and strokes.           |
| `feat:svg2/interact-hit-stroke-region`, `val:pointer-events/visibleStroke`                 | divergent | low    | S to M | The stroke hit band is twice the painted stroke width and ignores caps, joins and dashes.                           |
| `feat:svg2/interact-hit-text-paint-and-visibility`                                         | divergent | low    | S      | Text with `fill="none" stroke="none"` still hits under the painted values.                                          |
| `feat:svg2/interact-a-nested-links-inert`, `feat:svg2/interact-a-link-in-text`             | divergent | low    | S to M | A nested link resolves to the innermost link; an `a` inside `text` is never reported.                               |
| `feat:css-ui-4/cursor-ua-link-rule`                                                        | divergent | low    | S      | The built-in `:link` cursor rule is discarded by the selector parser.                                               |

### Painting properties

Ledger: [painting_properties](../spec_audit/painting_properties.md). 191 rows: 140 `conformant`, 12
`conformant-untested`, 19 `partial`, 3 `divergent`, 9 `missing`, 4 `not-applicable`, 3
`spec-ambiguity`, 1 `legacy`.

The paint grammar including `context-fill` and `context-stroke`, fill rules, stroke width, caps,
joins, miter limit and dashing on shapes and text, inheritance, `paint-order`, the marker
properties, `image-rendering` and `non-scaling-stroke` on paths are conformant: 83 of 112 value rows
and 37 of 55 feature rows have asserting tests.

| Key                                                                                                                                                     | Class            | Impact | Size   | Gap                                                                                                                                |
| ------------------------------------------------------------------------------------------------------------------------------------------------------- | ---------------- | ------ | ------ | ---------------------------------------------------------------------------------------------------------------------------------- |
| `feat:svg2/painting-vector-effect-markers`                                                                                                              | partial          | medium | S      | Markers on a shape with `non-scaling-stroke` still scale with the element transform.                                               |
| `val:stroke-width/negative`, `val:stroke-dasharray/negative`                                                                                            | partial          | low    | S      | The declaration is dropped as required, but a negative presentation attribute takes the parent's value instead of the initial one. |
| `feat:svg2/painting-presentation-attribute-invalid-value`                                                                                               | divergent        | low    | S      | An invalid presentation attribute is ignored instead of acting as the initial value.                                               |
| `feat:svg2/painting-css-declarations-require-units`                                                                                                     | divergent        | low    | S      | Unitless lengths are accepted in the CSS declarations of most length properties.                                                   |
| `prop:color-interpolation`, `feat:svg2/painting-color-interpolation-gradient-stops`                                                                     | partial, missing | low    | M      | Consumed only by luminance masks.                                                                                                  |
| `prop:shape-rendering`, `prop:vector-effect`                                                                                                            | missing, partial | low    | S to M | `shape-rendering` has no consumer; the three at-risk `vector-effect` values behave as `none`.                                      |
| `feat:svg2/painting-stroke-zero-length-subpath`, `feat:svg2/painting-stroke-dash-closed-subpath-seam`, `feat:svg2/painting-stroke-dash-resource-limits` | partial          | low    | S      | The two renderers disagree; see the disagreement table.                                                                            |

### Text and font properties

Ledger: [text_font_properties](../spec_audit/text_font_properties.md). 566 rows: 146 `conformant`, 8
`conformant-untested`, 113 `partial`, 7 `divergent`, 254 `missing`, 23 `not-applicable`, 1
`spec-ambiguity`, 14 `legacy`.

This ledger audits CSS Fonts 4, CSS Text 3, CSS Text Decoration 3, CSS Writing Modes 4, CSS Inline
3, UAX #9, the font formats and both WOFF versions, and holds 61 of the 137 medium rows. Font
weight, width and style matching, `font-kerning`, `white-space` processing, text decoration lines,
styles and colors, `writing-mode` and `text-orientation` for the Level 3 values, the UAX #9 rules
themselves, and TrueType, CFF and WOFF decoding are conformant. Most `missing` rows are values of
properties that do not exist: the `font-variant` longhands (60), text alignment and justification
(40), text decoration extras (27), line breaking (16), and the CSS Text 4 white-space longhands
(15).

| Key                                                                                                                                                                                                 | Class            | Impact       | Size    | Gap                                                                                                                                                                                                                                                                                                                          |
| --------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------- | ---------------- | ------------ | ------- | ---------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------- |
| `prop:font-family`, `val:font-family/serif`, `val:font-family/monospace`, `val:font-family/cursive`, `val:font-family/fantasy`                                                                      | partial          | high, medium | S to M  | Every generic family draws the embedded sans-serif face unless the host maps it.                                                                                                                                                                                                                                             |
| `feat:css-fonts-4/@font-face`, `feat:css-fonts-4/font-face-src`, `feat:css-fonts-4/font-face-unicode-range`                                                                                         | partial, missing | high, medium | M to L  | Only family, `src` and three matching descriptors; `local()` never resolves; no `unicode-range`, so subsetted web-font sheets use one subset.                                                                                                                                                                                |
| `feat:css-fonts-4/font-face-font-family`                                                                                                                                                            | partial          | low          | S       | Strings and multi-word names are read whole; a lone unquoted `emoji` or `fangsong` is rejected.                                                                                                                                                                                                                              |
| `feat:uax9/application-scope`, `prop:direction`, `val:direction/rtl`                                                                                                                                | partial          | medium       | M to L  | Reordering skips text with `inline-size`, preserved newlines or tabs, and some vertical text; a right-to-left base is ignored in vertical text and does not mirror the anchor on a path.                                                                                                                                     |
| `prop:unicode-bidi`, `val:unicode-bidi/embed`, `val:unicode-bidi/isolate`, `feat:uax9/HL3-css-embedding-controls`                                                                                   | partial          | medium, low  | S to M  | All six values work in horizontal text; they are not applied with `inline-size`, preserved newlines or tabs, or in vertical text.                                                                                                                                                                                            |
| `prop:font-variant`, `prop:font-variant-ligatures`, `prop:font-feature-settings`, `prop:font-variation-settings`                                                                                    | partial, missing | medium       | M       | `font-variant` is one enum with the CSS 2.1 values; no feature or variation control.                                                                                                                                                                                                                                         |
| `feat:font-format/colr-v0`, `feat:font-format/colr-v1`, `feat:font-format/cbdt`, `feat:font-format/sbix`, `feat:font-format/svg-table`, `feat:font-format/variable-fonts`, `feat:font-format/woff2` | missing, partial | medium, low  | S to XL | No COLR; CBDT/CBLC is full-tier and host-font-only. Trusted sbix PNG/dupe strikes and bounded secure-static OpenType SVG glyphs work in both tiers (trusted faces only in the simple tier), with the SVG profile gaps recorded in the ledger; document variable fonts draw at the default instance; WOFF2 is full-tier only. |
| `feat:css-fonts-4/default-features`, `feat:font-format/kern-gpos-gsub`, `feat:uax9/shaping-with-reordering`                                                                                         | partial          | medium       | L       | The basic backend has pair kerning, small-caps substitutions and emoji joiner sequences only: no general ligatures, joining or mark positioning.                                                                                                                                                                             |
| `feat:css-text-3/line-breaking-uax14`, `prop:word-break`, `prop:text-align`                                                                                                                         | missing          | medium       | M to L  | No Unicode line breaking and no alignment property.                                                                                                                                                                                                                                                                          |
| `prop:line-height`                                                                                                                                                                                  | partial          | low          | M       | Every line uses the value of the `text` element; a larger value on a `tspan` does not grow its line.                                                                                                                                                                                                                         |
| `prop:text-transform`, `val:text-transform/uppercase`, `val:text-transform/lowercase`, `val:text-transform/capitalize`                                                                              | partial, missing | medium       | M       | Two of six keywords; case mapping is missing.                                                                                                                                                                                                                                                                                |
| `val:text-orientation/mixed`                                                                                                                                                                        | divergent        | medium       | M       | Uses a code point threshold instead of UAX #50.                                                                                                                                                                                                                                                                              |
| `prop:dominant-baseline`, `prop:alignment-baseline`                                                                                                                                                 | partial          | medium       | M       | Baselines are fixed fractions of ascent and descent; alignment follows the resvg model instead of aligning to the parent's baseline.                                                                                                                                                                                         |
| `prop:vertical-align`                                                                                                                                                                               | missing          | medium       | S       | The shorthand is not registered, although both of its longhands are.                                                                                                                                                                                                                                                         |
| `prop:font-size`, `prop:letter-spacing`                                                                                                                                                             | partial          | medium, low  | S       | The `font-size` keywords `xxx-large` and `math` are missing; `letter-spacing` is applied after the last cluster and does not disable optional ligatures; both accept unitless CSS values.                                                                                                                                    |
| `val:font-weight/bolder`, `val:font-weight/lighter`                                                                                                                                                 | divergent        | low          | S       | The relative weight table is wrong at its edges.                                                                                                                                                                                                                                                                             |
| `feat:woff2/reserved-field`                                                                                                                                                                         | divergent        | low          | S       | A nonzero reserved field is rejected, which the Recommendation forbids.                                                                                                                                                                                                                                                      |
| `val:text-decoration-line/blink`, `val:word-spacing/<percentage>`, `feat:css-text-3/segment-break-transformation`                                                                                   | divergent        | low          | S       | `blink` invalidates the declaration; percentages use the SVG 1.1 basis; a segment break between CJK characters leaves a space.                                                                                                                                                                                               |

### Styling chapter and its properties

Ledger: [styling_properties](../spec_audit/styling_properties.md). 375 rows: 170 `conformant`, 92
`conformant-untested`, 18 `partial`, 10 `divergent`, 61 `missing`, 20 `not-applicable`, 2
`spec-ambiguity`, 2 `legacy`.

160 of the rows are registration cross-checks, and 78 of the 92 `conformant-untested` rows are among
them. The rows this ledger owns in full are solid: `display` (21 conformant), `visibility`,
`opacity`, `overflow` on viewport elements, `isolation`, all `mix-blend-mode` values, inheritance,
several `style` elements, presentation attribute specificity, `!important`, and the CSS-wide
keywords `initial`, `inherit` and `unset`. 14 of the 88 required properties are `missing`, among
them `transform-box`, `vertical-align`, `text-align`, `font-feature-settings` and the `font-variant`
longhands.

| Key                                                                                                                                   | Class     | Impact | Size   | Gap                                                                                                        |
| ------------------------------------------------------------------------------------------------------------------------------------- | --------- | ------ | ------ | ---------------------------------------------------------------------------------------------------------- |
| `feat:svg2/styling-css-xml-stylesheet-pi`                                                                                             | missing   | medium | M      | The instruction parses; the external sheet is never loaded or applied.                                     |
| `feat:svg2/styling-css-at-media`                                                                                                      | missing   | high   | M      | `@media` blocks are dropped.                                                                               |
| `feat:svg2/styling-presattr-invalid-value-initial`                                                                                    | divergent | medium | S      | An invalid presentation attribute is ignored.                                                              |
| `feat:svg2/styling-style-element-media`, `feat:svg2/styling-link-element-stylesheet`                                                  | missing   | medium | M      | No `media` check; no HTML-namespace `link` style sheets.                                                   |
| `feat:svg2/styling-css-pseudo-class-link`                                                                                             | missing   | medium | S      | `:link` is a parse error; the other required pseudo-classes have low rows with the same cause.             |
| `feat:svg2/styling-required/transform-box`, `feat:svg2/styling-required/vertical-align`                                               | missing   | medium | M      | Required properties with no registry entry.                                                                |
| `feat:svg2/styling-ua-opentype-root-context`                                                                                          | partial   | medium | M      | SVG glyph documents receive solid context paints only, without the context opacity and stroke metrics.     |
| `feat:css-syntax-3/property-name-case-insensitive`                                                                                    | divergent | low    | S      | `FILL: red` is an unknown property.                                                                        |
| `feat:svg2/styling-presattr/transform`                                                                                                | divergent | low    | S      | A plain `transform` attribute on `pattern` or a gradient changes the paint server.                         |
| `feat:svg2/styling-presattr-extra/inline-size`, `feat:svg2/styling-presattr-extra/text-orientation`                                   | divergent | low    | S      | Accepted as presentation attributes although the CR table does not list them.                              |
| `feat:svg2/render-display-none-on-mask-pattern-marker`                                                                                | divergent | low    | S      | `display="none"` on a `mask`, `pattern` or `marker` empties it.                                            |
| `feat:svg2/render-overflow-on-image`, `feat:svg2/render-overflow-on-pattern`, `feat:svg2/render-overflow-nested-svg-stacking-context` | divergent | low    | S to M | `overflow` is not honored on `image` and `pattern`; a nested `svg` is not a stacking context for blending. |
| `feat:svg2/styling-presattr-svg-namespace-only`                                                                                       | divergent | low    | S      | A presentation attribute on a foreign-namespace element sets the property.                                 |

### CSS syntax, values and SVG data types

Ledger: [css_syntax_values](../spec_audit/css_syntax_values.md). 355 rows: 160 `conformant`, 14
`conformant-untested`, 58 `partial`, 17 `divergent`, 76 `missing`, 30 `not-applicable`.

The tokenizer (31 of 35 rows conformant), the parser entry points, error recovery, the An+B
microsyntax, custom properties with `var()` (12 of 15), the math functions (33 of 37), the absolute
units, and style attribute parsing are solid. 36 length unit rows are `partial` because some
consumers resolve them against default font metrics. Whole sections are absent: media queries (42),
conditional rules (12) and nesting (7).

| Key                                                                                                                                                                  | Class              | Impact | Size   | Gap                                                                                                                                                                               |
| -------------------------------------------------------------------------------------------------------------------------------------------------------------------- | ------------------ | ------ | ------ | --------------------------------------------------------------------------------------------------------------------------------------------------------------------------------- |
| `feat:css-conditional-3/at-media`, `feat:css-conditional-3/conditional-group-processing`                                                                             | missing            | high   | M      | Conditional group rules are dropped.                                                                                                                                              |
| `feat:css-values-4/math-calc`                                                                                                                                        | partial            | low    | S      | Accepted for lengths, percentages, numbers, angles, colors, transforms and filter amounts; not in the `cursor` hotspot, `glyph-orientation-vertical` or `@font-face` descriptors. |
| `feat:css-conditional-3/at-supports`                                                                                                                                 | missing            | medium | S      | Dropped; could be answered by trial parsing.                                                                                                                                      |
| `feat:mediaqueries-4/media-query-list`, `feat:mediaqueries-4/viewport-for-svg`, `feat:mediaqueries-4/style-element-media-attribute`                                  | missing, divergent | medium | S to M | No media query parser or evaluator, and no defined viewport for one.                                                                                                              |
| `feat:css-syntax-3/consume-block-contents`, `feat:css-syntax-3/parse-block-contents`, `feat:css-nesting-1/nested-style-rules`, `feat:css-nesting-1/nesting-selector` | divergent, missing | medium | S to M | The older declaration-list algorithm; nested rules swallow the next declaration.                                                                                                  |
| `feat:css-values-4/unit-em`, `feat:css-values-4/unit-rem`                                                                                                            | partial            | medium | M      | Marker size and reference point, mask and filter regions, primitive subregions and gradient coordinates still resolve against a default 16px font.                                |
| `feat:css-syntax-3/declaration-name-case-insensitive`                                                                                                                | divergent          | low    | S      | Property names are matched as written.                                                                                                                                            |
| `feat:css-values-4/unitless-nonzero-length-in-css`                                                                                                                   | divergent          | low    | S      | `font-size: 12` and `letter-spacing: 2` are accepted from a style sheet, as are unitless sizes on `image`, `use` and nested `svg`; the basic shapes are strict.                   |
| `feat:css-variables-1/dependency-cycles`                                                                                                                             | divergent          | low    | S      | A reference inside an unused `var()` fallback does not count toward a cycle.                                                                                                      |
| `feat:svg2-types/other-attr-css-grammar-parsing`                                                                                                                     | divergent          | low    | S      | `x1=" 10"` and `x1="10 "` fail.                                                                                                                                                   |
| `feat:css-namespaces-3/default-namespace`, `feat:css-namespaces-3/qualified-name-in-type-selector`                                                                   | divergent          | low    | M      | Namespace prefixes are compared as text; rated medium in [selectors_cascade](../spec_audit/selectors_cascade.md).                                                                 |

### Selectors and the cascade

Ledger: [selectors_cascade](../spec_audit/selectors_cascade.md). 200 rows: 96 `conformant`, 4
`conformant-untested`, 12 `partial`, 12 `divergent`, 26 `missing`, 50 `not-applicable`.

Compound and complex selectors, attribute selector operators, the logical combinations `:is()`,
`:where()`, `:not()` and `:has()`, the tree-structural pseudo-classes (12 of 14 rows conformant),
specificity computation, the cascade order, inheritance, cascade layers (7 of 8 applicable rows),
`@import`, origins and `!important` are solid. 30 of the 50 `not-applicable` rows are the
resource-state and input pseudo-classes, which have no meaning in SVG.

| Key                                                                                                              | Class            | Impact | Size   | Gap                                                                                                    |
| ---------------------------------------------------------------------------------------------------------------- | ---------------- | ------ | ------ | ------------------------------------------------------------------------------------------------------ |
| `feat:css-cascade-4/filtering`                                                                                   | partial          | high   | M      | Conditional rules are never true.                                                                      |
| `feat:selectors-4/default-namespace-unprefixed-type-selector`                                                    | divergent        | medium | M      | `rect {}` matches nothing in a document that writes `<svg:rect>`; the built-in rules are affected too. |
| `feat:selectors-4/link`, `feat:selectors-4/hover`, `feat:selectors-4/lang`, `feat:selectors-3/conformance-floor` | missing, partial | medium | S to M | Required pseudo-classes are parse errors that drop the rule.                                           |
| `feat:css-cascade-4/at-import-media-query`                                                                       | partial          | medium | M      | Only `all` is honored on `@import`; `@import url(a.css) screen` is discarded.                          |
| `feat:selectors-4/unsupported-pseudo-element-handling`                                                           | divergent        | low    | S      | `rect, text::first-line { fill: red }` paints `rect`; the rule should be dropped.                      |
| `feat:selectors-4/case-sensitivity-element-names`                                                                | divergent        | low    | S      | `RECT {}` styles `rect`.                                                                               |
| `feat:selectors-4/compound-selector-grammar-order`, `feat:selectors-4/id-selector-hash-must-be-identifier`       | divergent        | low    | S      | `[x]rect` and `#1a` are accepted.                                                                      |
| `feat:selectors-4/scope`, `feat:selectors-4/child-indexed-without-parent`                                        | divergent        | low    | S      | `:scope` and the indexed pseudo-classes never match the root.                                          |

### Color, compositing and the rendering model

Ledger: [color_compositing](../spec_audit/color_compositing.md). 351 rows: 135 `conformant`, 36
`conformant-untested`, 16 `partial`, 14 `divergent`, 101 `missing`, 43 `not-applicable`, 5
`spec-ambiguity`, 1 `legacy`.

Hex, `rgb()`, `hsl()`, `lab()` and `lch()` parsing, the named colors, `currentcolor`, all sixteen
Level 1 `mix-blend-mode` values plus Level 2 `plus-lighter`, and `isolation` (24 rows conformant),
group opacity, the painter's order and stacking rules, `display` and `visibility`, and PNG and JPEG
decoding are solid on both renderers. 41 `missing` rows are CSS Color 5, a Working Draft, and 20 are
system colors and related keywords.

| Key                                                                                                                                  | Class            | Impact | Size   | Gap                                                                                                                                                                                                 |
| ------------------------------------------------------------------------------------------------------------------------------------ | ---------------- | ------ | ------ | --------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------- |
| `prop:color`                                                                                                                         | partial          | medium | M      | Partial only through its grammar: `oklab()`, `oklch()`, `color()` and the system colors are missing.                                                                                                |
| `val:color/hwb()`                                                                                                                    | partial          | low    | S      | Number components and `none` are rejected.                                                                                                                                                          |
| `val:color/oklab()`, `val:color/oklch()`, `val:color/color()`, `val:color/color()-display-p3`, `feat:css-color-4/color-type-grammar` | missing, partial | medium | S to M | Rejected; the paint silently falls back.                                                                                                                                                            |
| `feat:svg2-render/standalone-document-white-backdrop`                                                                                | partial          | low    | S      | Both renderers return a transparent canvas; the CR requires an opaque white backdrop for a top-level document.                                                                                      |
| `feat:compositing-1/image-content-is-isolated`, `feat:svg2-render/svg-element-is-isolated-group`                                     | divergent        | low    | S      | Blending inside an SVG image or a nested `svg` reaches content outside it.                                                                                                                          |
| `feat:svg2-render/overflow-image`                                                                                                    | divergent        | low    | S      | `overflow: visible` is ignored on `image`.                                                                                                                                                          |
| `val:color/rgb()-modern-mixed-number-percentage`, `val:color/hsl()-modern-numbers`                                                   | divergent        | low    | S      | `rgb(255 50% 0)` and `hsl(120 100 50)` are rejected.                                                                                                                                                |
| `feat:css-color-4/gamut-mapping`                                                                                                     | divergent        | low    | M      | Out-of-gamut colors are clipped per channel.                                                                                                                                                        |
| `feat:compositing-1/blend-fallback-on-non-copyable-target`                                                                           | divergent        | low    | S      | The GPU renderer falls back to source-over when the target cannot be copied from.                                                                                                                   |
| `feat:css-color-4/non-rgba-storage-paths`                                                                                            | partial          | low    | S      | Two residual paths: `currentcolor` can reach an RGB accessor for a filter primitive without a computed style (reachability unverified), and the command-line `--background` option rejects `hsl()`. |

### Transforms and coordinate systems

Ledger: [transforms_coordinates](../spec_audit/transforms_coordinates.md). 254 rows: 141
`conformant`, 26 `conformant-untested`, 22 `partial`, 6 `divergent`, 17 `missing`, 38
`not-applicable`, 4 `spec-ambiguity`.

The `transform` attribute grammar (17 of 22 rows conformant), the 2D transform functions and their
order in CSS lists, the view-box reference box, the root transform, `preserveAspectRatio` and the
equivalent transform (19 conformant), `viewBox`, viewport establishment, object bounding box units
and the unit conversions are solid. There is no high row; the four medium rows are `transform-box`
and white space around `viewBox`.

| Key                                                                                               | Class            | Impact | Size   | Gap                                                                                                                                    |
| ------------------------------------------------------------------------------------------------- | ---------------- | ------ | ------ | -------------------------------------------------------------------------------------------------------------------------------------- |
| `prop:transform`                                                                                  | partial          | low    | S      | An empty CSS value parses as the identity, some zero spellings in `rotate()` are rejected, and list interpolation is incomplete.       |
| `prop:transform-origin`                                                                           | partial          | low    | S      | The three-value form is rejected, two keyword orders are wrong, and a unitless nonzero number is accepted in CSS.                      |
| `prop:transform-box`, `val:transform-box/fill-box`, `feat:svg2/coords-transform-property-support` | missing, partial | medium | S to M | `transform-box` is not registered; it is the one gap with visible effect in `transform` support.                                       |
| `feat:svg2/coords-viewbox-surrounding-whitespace`                                                 | divergent        | medium | S      | A `viewBox` with surrounding white space is dropped.                                                                                   |
| `feat:svg2/coords-bbox-nonrendered-not-contributing`, `feat:svg2/coords-bbox-alg-container`       | partial          | low    | S      | An unselected `switch` child, or a child whose conditional attributes fail, still inflates the box that `objectBoundingBox` units use. |
| `val:transform-origin/three-value-form`                                                           | divergent        | low    | S      | The three-value form drops the whole declaration.                                                                                      |
| `feat:svg2/coords-intrinsic-ratio-ignores-preserveAspectRatio`                                    | divergent        | low    | S      | The intrinsic ratio ignores `preserveAspectRatio="none"`.                                                                              |
| `feat:svg2/coords-default-object-size-300x150`                                                    | divergent        | low    | S      | The default size is a documented API default of 512, not 300 by 150.                                                                   |
| `feat:svg2/coords-par-surrounding-whitespace`                                                     | divergent        | low    | S      | Trailing white space after `meet` or `slice` is an error.                                                                              |
| `prop:translate`, `prop:rotate`, `prop:scale`                                                     | missing          | low    | M      | The individual transform properties of CSS Transforms 2 (a Working Draft).                                                             |

### XML and data formats

Ledger: [xml_data_formats](../spec_audit/xml_data_formats.md). 162 rows: 64 `conformant`, 5
`conformant-untested`, 32 `partial`, 30 `divergent`, 19 `missing`, 10 `not-applicable`, 2
`spec-ambiguity`.

Element and attribute parsing, namespace resolution for elements, UTF-8 and UTF-16 input, internal
entities in documents of any size, entity depth bounds, refusal of external entities, the SVG
namespace requirement on the root, URL reference processing for same-document and external targets
(12 rows conformant), and bounded gzip inflation are solid. There is no high row. Most of the 30
divergent rows are places where the parser is lenient where XML requires a fatal error. The ledger
also lists the places outside the parser that scan XML text by hand.

| Key                                                                                                          | Class              | Impact | Size   | Gap                                                                                                                                      |
| ------------------------------------------------------------------------------------------------------------ | ------------------ | ------ | ------ | ---------------------------------------------------------------------------------------------------------------------------------------- |
| `feat:xml/prod-17-PITarget`, `feat:svg2-conform/interpreter-xml-constructs`                                  | partial            | low    | S to M | `<?XML ...?>` is accepted as the XML declaration; attribute-list defaults and parameter entities between declarations are not supported. |
| `feat:xml/limit-entity-expansion-bytes`                                                                      | divergent          | low    | S      | An entity reference that expands past 64 KiB of output silently stays literal instead of raising an error.                               |
| `feat:xml/limit-tree-nodes`                                                                                  | divergent          | low    | S      | A document with more than 65,536 elements fails by default; the bound is intentional, documented and configurable.                       |
| `feat:xml/error-recovery-policy`                                                                             | divergent          | medium | M      | Well-formedness violations are accepted silently.                                                                                        |
| `feat:xml-names/xlink-namespace-matching`                                                                    | divergent          | medium | S      | XLink is matched by the literal prefix: `href` under another bound prefix is ignored, and an unbound `xlink:` prefix is honored.         |
| `feat:xml-stylesheet/pa-href`, `feat:xml-stylesheet/pa-type`, `feat:xml-stylesheet/pseudo-attribute-parsing` | missing            | medium | S to M | Nothing reads the parsed style sheet instruction.                                                                                        |
| `feat:xml/wfc-uniqattspec`                                                                                   | divergent          | low    | S      | `<rect fill="red" fill="green"/>` renders green with no diagnostic.                                                                      |
| `feat:xml/entity-wellformed-replacement`                                                                     | divergent          | low    | M      | An entity value can split an element.                                                                                                    |
| `feat:xml/entity-included-in-literal`, `feat:xml/avn-entityref-recursive`                                    | divergent, partial | low    | S      | A quote character that comes from an entity ends the attribute value, and the tag then fails to parse.                                   |
| `feat:xml/prod-76-NDataDecl`                                                                                 | divergent          | low    | S      | A well-formed document that declares an unparsed entity is rejected.                                                                     |
| `feat:data-url/scheme-and-base64-token-case`                                                                 | divergent          | low    | S      | `DATA:` and `;BASE64` are not recognized.                                                                                                |
| `feat:xml/entity-external-not-fetched`                                                                       | partial            | low    | S      | External entities are correctly not fetched, but the literal reference text appears with no warning.                                     |
| `feat:svgz/multi-member-gzip`                                                                                | divergent          | low    | S      | Later gzip members are ignored.                                                                                                          |

## Renderer and Backend Disagreements

Each row is a place where the CPU renderer and the Geode GPU renderer, or the basic and HarfBuzz
text backends, produce different output for the same document by code reading. Each is a conformance
defect in at least one of them. Rows marked "neither" match the specification on neither side.

| Area                                                   | CPU renderer                                              | Geode GPU renderer                                                                                                                | Which matches the specification                           | Row                                                                                                                                  |
| ------------------------------------------------------ | --------------------------------------------------------- | --------------------------------------------------------------------------------------------------------------------------------- | --------------------------------------------------------- | ------------------------------------------------------------------------------------------------------------------------------------ |
| Dash that straddles the start of a closed subpath      | The two dashes are merged with a join                     | Two butt ends                                                                                                                     | Geode follows the CR text literally; CPU matches browsers | `feat:svg2/painting-stroke-dash-closed-subpath-seam` in [painting_properties](../spec_audit/painting_properties.md)                  |
| Zero-length closed subpath with a round or square cap  | Draws the dot                                             | Draws nothing for `M 30,30 Z`                                                                                                     | CPU                                                       | `feat:svg2/painting-stroke-zero-length-subpath` in [painting_properties](../spec_audit/painting_properties.md)                       |
| Dash resource limits                                   | A work budget rejects the draw; no entry cap              | Solid stroke above 256 dash entries; emission stops after 65,536 dashes per subpath; the outline is dropped past an iteration cap | neither (both are resource bounds)                        | `feat:svg2/painting-stroke-dash-resource-limits` in [painting_properties](../spec_audit/painting_properties.md)                      |
| `mix-blend-mode` when the target cannot be copied from | No fallback                                               | Falls back to source-over silently                                                                                                | CPU                                                       | `feat:compositing-1/blend-fallback-on-non-copyable-target` in [color_compositing](../spec_audit/color_compositing.md)                |
| Primitive subregion with a negative size               | The box is normalized to a positive region                | Clamped to empty                                                                                                                  | Geode                                                     | `feat:filter-effects-1/subregion-negative-or-zero-size` in [filters_core](../spec_audit/filters_core.md)                             |
| `mask` with a negative width or height                 | The masked element is hidden                              | The box is normalized and masked content shows                                                                                    | CPU                                                       | `feat:css-masking-1/mask-zero-or-negative-size` in [clipping_masking](../spec_audit/clipping_masking.md)                             |
| Filter over the work or memory budget                  | The filter is refused and the element is omitted          | Retried in tiles or on a reduced raster, omitted only past the coarsest one                                                       | neither (both are resource bounds)                        | `feat:filter-effects-1/implementation-limits` in [filters_core](../spec_audit/filters_core.md)                                       |
| `feTurbulence` fractal noise with zero octaves         | White at half alpha                                       | The reference value                                                                                                               | Geode                                                     | `val:numOctaves/zero` in [filters_generators_lighting](../spec_audit/filters_generators_lighting.md)                                 |
| Lighting border pixels                                 | Border kernels at the filter raster edge                  | Border kernels at the bounds of the input's subregion; transparent outside                                                        | neither (both use the wrong factors)                      | `feat:filter-effects-1/lighting-surface-normal-edges` in [filters_generators_lighting](../spec_audit/filters_generators_lighting.md) |
| `feTile` input subregion past the raster edge          | Origin clamped to the raster, which shifts the tile phase | Phase kept; transparent outside the raster                                                                                        | Geode for the phase                                       | `val:feTile/input-subregion` in [filters_generators_lighting](../spec_audit/filters_generators_lighting.md)                          |
| `feMorphology` erode at the raster border              | Samples beyond the raster are ignored                     | Samples beyond the texture are transparent                                                                                        | Geode                                                     | `feat:filter-effects-1/feMorphology-kernel` in [filters_generators_lighting](../spec_audit/filters_generators_lighting.md)           |

| Area                                   | Basic text backend                                                                                                           | HarfBuzz text backend                                  | Row                                                                                                                                                                           |
| -------------------------------------- | ---------------------------------------------------------------------------------------------------------------------------- | ------------------------------------------------------ | ----------------------------------------------------------------------------------------------------------------------------------------------------------------------------- |
| Document fonts (`@font-face`)          | Replaced by the embedded fallback face                                                                                       | Used                                                   | `feat:css-fonts-4/@font-face` in [text_font_properties](../spec_audit/text_font_properties.md); `feat:svg2/text-font-fallback` in [text_layout](../spec_audit/text_layout.md) |
| WOFF2                                  | Cannot load                                                                                                                  | Loads                                                  | `feat:font-format/woff2` in [text_font_properties](../spec_audit/text_font_properties.md)                                                                                     |
| OpenType layout (GSUB, GPOS)           | Pair kerning, small-caps substitutions and emoji joiner sequences; no general ligatures, contextual forms or mark attachment | Full shaping                                           | `feat:css-fonts-4/default-features`, `feat:font-format/kern-gpos-gsub` in [text_font_properties](../spec_audit/text_font_properties.md)                                       |
| Arabic and other cursive scripts       | Isolated forms in every layout                                                                                               | Joined                                                 | `feat:uax9/shaping-with-reordering` in [text_font_properties](../spec_audit/text_font_properties.md)                                                                          |
| Text outside the bidi reordering scope | Logical order                                                                                                                | Per-run direction detection, no reordering across runs | `feat:uax9/application-scope` in [text_font_properties](../spec_audit/text_font_properties.md)                                                                                |
| Vertical alternates                    | Absent, so brackets and small kana keep their horizontal forms; vertical metrics are read                                    | Applied from the font                                  | `feat:font-format/vertical-metrics`, `feat:css-writing-modes-4/vertical-typesetting` in [text_font_properties](../spec_audit/text_font_properties.md)                         |
| Color bitmap glyphs                    | Trusted sbix PNG/dupe strikes from validated document fonts                                                                  | The same sbix subset, plus CBDT/CBLC from host fonts   | `feat:font-format/sbix`, `feat:font-format/cbdt` in [text_font_properties](../spec_audit/text_font_properties.md)                                                             |
| CFF2 outlines                          | No decoder (unverified by test)                                                                                              | Static CFF2 loads                                      | `feat:font-format/cff2` in [text_font_properties](../spec_audit/text_font_properties.md)                                                                                      |
| Ligatures under `letter-spacing`       | Not applicable (no general ligatures)                                                                                        | Optional ligatures are not disabled for spaced text    | `feat:svg2/text-ligature-letter-spacing` in [text_layout](../spec_audit/text_layout.md)                                                                                       |
| Ligatures across `tspan` boundaries    | Only emoji joiner sequences                                                                                                  | Optional ligatures form between compatible spans       | `feat:svg2/text-ligature-not-across-text-nodes` in [text_layout](../spec_audit/text_layout.md)                                                                                |

## Specification Ambiguities and Legacy Behavior

### Ambiguities and conflicts

All 44 `spec-ambiguity` rows, with rows about one question merged. "Internal" means the CR or the
dependent TR contradicts itself; "cross" means two specifications conflict; "silent" means the text
gives no rule. None of these needs a code change until the question is decided; several are worth
reporting to the working group.

| Question                                             | Kind     | The texts                                                                                                                                                                   | Donner does                                                                                                                                                           | Rows                                                                                                                                                                                                                                                                                                                    |
| ---------------------------------------------------- | -------- | --------------------------------------------------------------------------------------------------------------------------------------------------------------------------- | --------------------------------------------------------------------------------------------------------------------------------------------------------------------- | ----------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------- |
| `rect` corner radius percentages                     | internal | The `rx` and `ry` property tables say percentages refer to the viewport width and height; the `rect` algorithm resolves them against the rectangle's used width and height. | The viewport basis, as browsers and resvg do.                                                                                                                         | `feat:svg2/rect-radii-percent-reference` in [shapes_paths](../spec_audit/shapes_paths.md)                                                                                                                                                                                                                               |
| `rect` with one zero radius                          | internal | The prose says a zero radius in either dimension gives square corners; the literal path steps still offset the lines by the non-zero radius.                                | Follows the prose.                                                                                                                                                    | `feat:svg2/rect-one-zero-radius` in [shapes_paths](../spec_audit/shapes_paths.md)                                                                                                                                                                                                                                       |
| Sign of arc radii and rotation in the path grammar   | internal | The arc production uses an unsigned number; the prose makes negative radii positive and the CR's own example has a negative rotation.                                       | Follows the prose and the examples.                                                                                                                                   | `feat:svg2/path-grammar-arc-number-sign` in [shapes_paths](../spec_audit/shapes_paths.md)                                                                                                                                                                                                                               |
| `visibility: hidden` inside a clip path              | cross    | SVG 2 rendering model: a hidden element still contributes to clipping paths. CSS Masking: a `clipPath` child made invisible does not contribute.                            | Follows CSS Masking and the resvg reference. A hidden element reached through a `use` child still contributes, so Donner is not consistent with either reading there. | `feat:svg2-render/visibility-hidden-in-clip` in [clipping_masking](../spec_audit/clipping_masking.md); `feat:svg2/render-visibility-hidden-clip-contribution` in [styling_properties](../spec_audit/styling_properties.md); noted on `val:visibility/hidden` in [color_compositing](../spec_audit/color_compositing.md) |
| `switch` language reordering                         | internal | The normative sentence requires SMIL `allowReorder="yes"` semantics (best language match); the element summary and the examples say the first matching child.               | Implements the reorder rule. Browsers implement first match.                                                                                                          | `feat:svg2/switch-allowreorder-language-priority` in [structure](../spec_audit/structure.md)                                                                                                                                                                                                                            |
| `systemLanguage` prefix direction                    | internal | The algorithm matches when the user language is a prefix of the attribute tag; the example in the same section describes the opposite.                                      | Follows the algorithm.                                                                                                                                                | `feat:svg2/conditional-systemlanguage-prefix-direction` in [structure](../spec_audit/structure.md)                                                                                                                                                                                                                      |
| Unknown elements in the SVG namespace                | silent   | The CR has no rule; earlier drafts rendered them as groups.                                                                                                                 | The element and its subtree do not render, as in browsers and resvg.                                                                                                  | `feat:svg2/unknown-svg-namespace-elements` in [structure](../spec_audit/structure.md)                                                                                                                                                                                                                                   |
| `overflow` on `text`                                 | internal | The overflow summary table lists `text` with a UA value of hidden; the UA style sheet has no rule for `text`.                                                               | Text is never overflow-clipped.                                                                                                                                       | `feat:svg2-render/overflow-text` in [clipping_masking](../spec_audit/clipping_masking.md) and in [color_compositing](../spec_audit/color_compositing.md); `feat:svg2/render-overflow-on-text` in [styling_properties](../spec_audit/styling_properties.md)                                                              |
| `overflow` initial value                             | internal | The table gives `visible`; the closing prose says `auto`.                                                                                                                   | No rendering difference.                                                                                                                                              | `feat:svg2-render/overflow-initial-value` in [color_compositing](../spec_audit/color_compositing.md)                                                                                                                                                                                                                    |
| `overflow: visible` on `pattern`                     | silent   | Rendering is explicitly undefined; implementers are encouraged to render the overflow.                                                                                      | Always clips to the tile.                                                                                                                                             | `feat:svg2/pattern-overflow-visible` in [paint_servers_markers_images](../spec_audit/paint_servers_markers_images.md); `feat:svg2-render/overflow-pattern` in [color_compositing](../spec_audit/color_compositing.md)                                                                                                   |
| Overflow clipping and hit testing                    | silent   | The interactivity chapter states the rule for clip paths only.                                                                                                              | Content outside a clipping viewport is hit.                                                                                                                           | `feat:svg2/interact-hit-overflow-clip` in [interactivity_accessibility](../spec_audit/interactivity_accessibility.md)                                                                                                                                                                                                   |
| Legacy `writing-mode` values                         | internal | The CR announces a mapping table "as follows" that is absent from the published page.                                                                                       | Uses the CSS Writing Modes 3 mapping.                                                                                                                                 | `prop:writing-mode` in [text_layout](../spec_audit/text_layout.md)                                                                                                                                                                                                                                                      |
| Shaped wrapping areas                                | internal | Two notes describe line boxes in a non-rectangular wrapping area, which the CR no longer defines a way to create.                                                           | Not applicable.                                                                                                                                                       | `feat:svg2/text-wrap-first-line-shift`, `feat:svg2/text-wrap-broken-lines` in [text_layout](../spec_audit/text_layout.md)                                                                                                                                                                                               |
| `baseline-shift` percentage basis                    | cross    | CSS Inline 3 uses the line height; SVG 1.1 used the font size; SVG 2 defers without restating.                                                                              | The font size, as the resvg references do, although the line height is computed.                                                                                      | `val:baseline-shift/<percentage>` in [text_font_properties](../spec_audit/text_font_properties.md)                                                                                                                                                                                                                      |
| Coincident radial gradient circles                   | silent   | No gradient is drawn when the start circle "fully overlaps" the end circle; equality is not addressed.                                                                      | Paints nothing.                                                                                                                                                       | `feat:svg2/radial-coincident-circles` in [paint_servers_markers_images](../spec_audit/paint_servers_markers_images.md)                                                                                                                                                                                                  |
| Fallback for a valid paint server on a zero-size box | silent   | The fallback color is defined for invalid references only.                                                                                                                  | Uses the fallback, matching the resvg reference.                                                                                                                      | `feat:svg2/painting-paint-server-zero-size-bbox-fallback` in [painting_properties](../spec_audit/painting_properties.md)                                                                                                                                                                                                |
| Join at the closing vertex of a closed subpath       | internal | Read literally, the stroke algorithm gives a closed undashed subpath caps and no closing join.                                                                              | Draws the join, as every implementation does.                                                                                                                         | `feat:svg2/painting-stroke-join-closed-subpath` in [painting_properties](../spec_audit/painting_properties.md)                                                                                                                                                                                                          |
| Combined `vector-effect` values                      | internal | The grammar is a single keyword; the prose tabulates combinations and refers to viewport and screen values the grammar does not define.                                     | Follows the grammar.                                                                                                                                                  | `val:vector-effect/multiple-values` in [painting_properties](../spec_audit/painting_properties.md); `feat:svg2/coords-vector-effect-combinations`, `feat:svg2/coords-vector-effect-nested-viewport-keywords` in [transforms_coordinates](../spec_audit/transforms_coordinates.md)                                       |
| Separator between transform functions                | internal | The production requires a comma or white space between functions, so `rotate(1)scale(2)` is not in the language.                                                            | Accepts adjacent functions, as browsers do.                                                                                                                           | `feat:css-transforms-1/svg-transforms-separator` in [transforms_coordinates](../spec_audit/transforms_coordinates.md)                                                                                                                                                                                                   |
| CSS syntax in the `transform` attribute              | cross    | SVG 2 parses presentation attributes with the property grammar, which would allow `rotate(45deg)`; CSS Transforms gives the attribute a number-only grammar.                | Units make the attribute invalid.                                                                                                                                     | `feat:svg2/coords-transform-attribute-css-syntax` in [transforms_coordinates](../spec_audit/transforms_coordinates.md)                                                                                                                                                                                                  |
| Gradient interpolation and premultiplication         | cross    | CSS Color 4 premultiplies before interpolating; the SVG 2 CR describes component-wise interpolation and never mentions premultiplication.                                   | Straight interpolation.                                                                                                                                               | `feat:css-color-4/interpolation-premultiplied-alpha` in [color_compositing](../spec_audit/color_compositing.md)                                                                                                                                                                                                         |
| Blending color space                                 | silent   | Compositing 1 names a blending color space and never defines how it is chosen; SVG 2 assigns it to `color-interpolation`.                                                   | sRGB.                                                                                                                                                                 | `feat:compositing-1/blending-color-space` in [color_compositing](../spec_audit/color_compositing.md)                                                                                                                                                                                                                    |
| Indirect `use` references in `clipPath`              | internal | An indirect reference is an error that voids the `clipPath`; the TR carries an open issue noting that no browser does this.                                                 | Ignores the offending child only, matching resvg.                                                                                                                     | `feat:css-masking-1/clippath-use-indirect-reference` in [clipping_masking](../spec_audit/clipping_masking.md)                                                                                                                                                                                                           |
| Default `mask` region                                | internal | The 2021 text defines the default region only when at least one of `x`, `y`, `width`, `height` is specified.                                                                | Always applies the default region, as SVG 1.1, browsers and resvg do.                                                                                                 | `feat:css-masking-1/mask-xywh-defaults-all-unspecified` in [clipping_masking](../spec_audit/clipping_masking.md)                                                                                                                                                                                                        |
| Zero or negative filter region                       | silent   | Filter Effects gives no rule (SVG 1.1 disabled rendering for zero and called negative an error).                                                                            | The negative case can leave part of the element rendered (unverified by execution).                                                                                   | `feat:filter-effects-1/filter-region-zero-or-negative-size` in [filters_core](../spec_audit/filters_core.md)                                                                                                                                                                                                            |
| A primitive in error                                 | silent   | Per-attribute fallbacks exist; there is no general in-error state for a primitive.                                                                                          | Per-attribute behavior.                                                                                                                                               | `feat:filter-effects-1/erroring-primitive` in [filters_core](../spec_audit/filters_core.md)                                                                                                                                                                                                                             |
| `feConvolveMatrix` `order` and target out of range   | silent   | The values are constrained; no fallback is stated.                                                                                                                          | An invalid `order` is treated as absent; out-of-range targets match the resvg references.                                                                             | `val:order/zero-or-negative`, `val:targetX/out-of-range` in [filters_core](../spec_audit/filters_core.md)                                                                                                                                                                                                               |
| `feMorphology` radius of zero on one axis            | silent   | A zero value disables the effect; one-axis zero is not addressed.                                                                                                           | A no-op on that axis, matching the resvg reference.                                                                                                                   | `val:radius/zero-one-axis` in [filters_generators_lighting](../spec_audit/filters_generators_lighting.md)                                                                                                                                                                                                               |
| Negative `baseFrequency` and `numOctaves`            | silent   | Negative values are unsupported; what is rendered is not defined.                                                                                                           | Transparent black for a negative frequency; a negative octave count acts as zero.                                                                                     | `val:baseFrequency/negative`, `val:numOctaves/negative` in [filters_generators_lighting](../spec_audit/filters_generators_lighting.md)                                                                                                                                                                                  |
| Number of light sources                              | silent   | The content model requires exactly one; none or several is not addressed.                                                                                                   | None gives transparent black; several uses the first. Both renderers agree.                                                                                           | `feat:filter-effects-1/lighting-light-source-count` in [filters_generators_lighting](../spec_audit/filters_generators_lighting.md)                                                                                                                                                                                      |
| Light `z` under `objectBoundingBox`                  | silent   | The TR does not say which box dimension scales `z`.                                                                                                                         | Uses the height.                                                                                                                                                      | `feat:filter-effects-1/lighting-light-coordinates-primitiveUnits` in [filters_generators_lighting](../spec_audit/filters_generators_lighting.md)                                                                                                                                                                        |
| `feImage` element reference placement                | silent   | The TR does not say whether the subregion origin offsets the referenced content.                                                                                            | Applies the offset and passes the resvg references.                                                                                                                   | `feat:filter-effects-1/feImage-element-reference` in [filters_generators_lighting](../spec_audit/filters_generators_lighting.md)                                                                                                                                                                                        |
| To-only `animateTransform`                           | silent   | The behavior is undefined.                                                                                                                                                  | `accumulate` is applied to the single keyframe.                                                                                                                       | `feat:svg-animations/animateTransform-to-animation` in [animation](../spec_audit/animation.md)                                                                                                                                                                                                                          |
| `xml:base`                                           | internal | The linking chapter resolves relative URLs as described in XML Base; the changes appendix says `xml:base` was removed.                                                      | Follows the removal.                                                                                                                                                  | `feat:xmlbase/xml-base-attribute` in [xml_data_formats](../spec_audit/xml_data_formats.md)                                                                                                                                                                                                                              |
| Rendering a malformed document                       | cross    | The CR error rule continues past an element in error; XML requires normal processing to stop at a well-formedness error.                                                    | Stops, as XML requires; element-level errors continue with warnings.                                                                                                  | `feat:svg2-conform/error-processing` in [xml_data_formats](../spec_audit/xml_data_formats.md)                                                                                                                                                                                                                           |

Conflicts that the ledgers record on rows of another class:

| Question                                           | The texts                                                                                                                                              | Donner does                                                                                                                                                                     | Row                                                                                                                                            |
| -------------------------------------------------- | ------------------------------------------------------------------------------------------------------------------------------------------------------ | ------------------------------------------------------------------------------------------------------------------------------------------------------------------------------- | ---------------------------------------------------------------------------------------------------------------------------------------------- |
| `feConvolveMatrix` `bias`                          | The formula weights `bias` by the result alpha; the attribute prose says the bias is added to each component.                                          | Implements the formula, asserted by `ConvolveMatrixTest.FloatBiasUsesResultAlpha` and `ConvolveMatrixTest.ByteBiasUsesResultAlpha`; the three resvg bias cases are render only. | `attr:bias@feConvolveMatrix` (`conformant`) in [filters_core](../spec_audit/filters_core.md)                                                   |
| Isolation of a nested `svg`                        | The CR says the `svg` element always creates an isolated group; Compositing 1 does not list it as an isolating feature.                                | Does not isolate, so blending inside a nested `svg` reaches content painted before it.                                                                                          | `feat:svg2-render/svg-element-is-isolated-group` (`divergent`) in [color_compositing](../spec_audit/color_compositing.md)                      |
| Invalid `mask` reference                           | CSS Masking counts a missing mask as a transparent black layer; its later section says a fetch error behaves as `none`.                                | Keeps the element visible, as browsers and resvg do.                                                                                                                            | `feat:css-masking-1/invalid-mask-reference` (`divergent`) in [clipping_masking](../spec_audit/clipping_masking.md)                             |
| Stroke bounding box                                | SVG 2 defines it from the stroke shape; CSS Masking Appendix B from an inflation formula.                                                              | Uses the tight stroke shape.                                                                                                                                                    | `val:clip-path/stroke-box` (`divergent`) in [clipping_masking](../spec_audit/clipping_masking.md)                                              |
| `kernelMatrix` with the wrong value count          | The TR text is explicit and carries an inline open issue on the rule; the resvg references render nothing.                                             | Transparent black.                                                                                                                                                              | `attr:kernelMatrix@feConvolveMatrix` (`divergent`) in [filters_core](../spec_audit/filters_core.md)                                            |
| Processing mode of an SVG image                    | The embedded content chapter calls for secure animated mode in an animated host; the linking chapter says fetched subresources use secure static mode. | Secure static mode.                                                                                                                                                             | `feat:svg2/image-svg-secure-mode` (`partial`) in [paint_servers_markers_images](../spec_audit/paint_servers_markers_images.md)                 |
| Marker orientation at the ends of a closed subpath | The CR sentence implies the bisector rule; the resvg references use the one-sided direction.                                                           | Follows the references.                                                                                                                                                         | `feat:svg2/marker-orient-closed-subpath` (`divergent`) in [paint_servers_markers_images](../spec_audit/paint_servers_markers_images.md)        |
| Turbulence gradient setup                          | The 2018 reference code adds a rejection step that the SVG 1.1 code and the resvg references lack.                                                     | Follows the SVG 1.1 form on both renderers.                                                                                                                                     | `feat:filter-effects-1/turbulence-gradient-setup` (`divergent`) in [filters_generators_lighting](../spec_audit/filters_generators_lighting.md) |
| Invalid presentation attribute                     | The CR text is explicit (the initial value applies); the ledgers note as general knowledge that browsers ignore the attribute.                         | Ignores the attribute.                                                                                                                                                          | `feat:svg2/styling-presattr-invalid-value-initial` (`divergent`) in [styling_properties](../spec_audit/styling_properties.md)                  |

### Legacy behavior

All 31 `legacy` rows: things Donner implements that the CR or the dependent TR removed. Each row
needs a keep-as-extension or remove decision; none changes the rendering of conforming content.

| Behavior                                     | Donner does                                                                                                                           | Rows                                                                                                                                                                                                                                                                                                                                                              |
| -------------------------------------------- | ------------------------------------------------------------------------------------------------------------------------------------- | ----------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------- |
| `stroke-linejoin: miter-clip`                | Implemented on both renderers. A CR-strict agent ignores the declaration.                                                             | `val:stroke-linejoin/miter-clip` in [painting_properties](../spec_audit/painting_properties.md)                                                                                                                                                                                                                                                                   |
| Removed `dominant-baseline` keywords         | `use-script` and `reset-size` act as `auto`; `no-change` copies the parent; `text-before-edge` and `text-after-edge` are accepted.    | `prop:dominant-baseline`, `val:dominant-baseline/use-script`, `val:dominant-baseline/no-change`, `val:dominant-baseline/reset-size` in [text_layout](../spec_audit/text_layout.md); the same three values plus `val:dominant-baseline/text-before-edge`, `val:dominant-baseline/text-after-edge` in [text_font_properties](../spec_audit/text_font_properties.md) |
| Removed `alignment-baseline` keywords        | `auto`, `before-edge`, `after-edge` and `hanging` are accepted and mapped.                                                            | `val:alignment-baseline/auto`, `val:alignment-baseline/before-edge`, `val:alignment-baseline/after-edge` in [text_layout](../spec_audit/text_layout.md) and in [text_font_properties](../spec_audit/text_font_properties.md); `val:alignment-baseline/hanging` in [text_font_properties](../spec_audit/text_font_properties.md)                                   |
| `baseline-shift: baseline`                   | Accepted.                                                                                                                             | `val:baseline-shift/baseline` in [text_layout](../spec_audit/text_layout.md) and in [text_font_properties](../spec_audit/text_font_properties.md)                                                                                                                                                                                                                 |
| `font-stretch: narrower` and `wider`         | One step relative to the parent.                                                                                                      | `val:font-stretch/narrower`, `val:font-stretch/wider` in [text_font_properties](../spec_audit/text_font_properties.md)                                                                                                                                                                                                                                            |
| `letter-spacing` percentages                 | Kept from SVG 1.1 instead of invalidating the declaration.                                                                            | `val:letter-spacing/<percentage>` in [text_font_properties](../spec_audit/text_font_properties.md)                                                                                                                                                                                                                                                                |
| `writing-mode: tb-lr`                        | Accepted as an extension.                                                                                                             | `val:writing-mode/tb-lr` in [text_font_properties](../spec_audit/text_font_properties.md)                                                                                                                                                                                                                                                                         |
| Presentation attributes the CR table lacks   | `color-rendering` and `glyph-orientation-horizontal` are accepted and ignored.                                                        | `feat:svg2/styling-presattr-extra/color-rendering`, `feat:svg2/styling-presattr-extra/glyph-orientation-horizontal` in [styling_properties](../spec_audit/styling_properties.md)                                                                                                                                                                                  |
| `requiredFeatures`                           | Stored; has no effect, which equals the CR result.                                                                                    | `feat:svg2/requiredfeatures-removed` in [structure](../spec_audit/structure.md)                                                                                                                                                                                                                                                                                   |
| Radial gradient with `r="0"`                 | Keeps the SVG 1.1 behavior, matching the resvg references.                                                                            | `feat:svg2/radial-r-zero` in [paint_servers_markers_images](../spec_audit/paint_servers_markers_images.md)                                                                                                                                                                                                                                                        |
| `href` inheritance between `filter` elements | Kept for SVG 1.1 content.                                                                                                             | `feat:filter-effects-1/filter-href-inheritance` in [filters_core](../spec_audit/filters_core.md)                                                                                                                                                                                                                                                                  |
| `specularExponent` range                     | Keeps the SVG 1.1 range of 1 to 128; below 1 gives transparent black, above 128 clamps.                                               | `attr:specularExponent@feSpecularLighting`, `val:specularExponent@feSpecularLighting/range` in [filters_generators_lighting](../spec_audit/filters_generators_lighting.md)                                                                                                                                                                                        |
| GIF decoding                                 | An extra image format; frame 0 renders at time zero and in secure static mode, and multi-frame files advance on the document clock.   | `feat:image-formats/gif` in [color_compositing](../spec_audit/color_compositing.md)                                                                                                                                                                                                                                                                               |

## Tests That Pin Non-Conformant Behavior

Existing tests that, by the ledgers' reading, assert the non-conformant result. The ledger row for a
gap may name more. Each must change in the same commit as the fix, and the change description must
say so. A passing resvg case whose reference encodes the divergent result is listed with the case
name.

| Test                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                      | What it asserts                                                                                        | Row                                                                                                                                                                                                                                          |
| --------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------- | ------------------------------------------------------------------------------------------------------ | -------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------- |
| `XMLParserTests.MaxElementsLimitAppliesToDataSplitByIgnoredComments` and the neighboring limit tests                                                                                                                                                                                                                                                                                                                                                                                                      | A document over the node limit is rejected; text split by comments counts toward it.                   | `feat:xml/limit-tree-nodes` in [xml_data_formats](../spec_audit/xml_data_formats.md)                                                                                                                                                         |
| `XMLParserTests.OversizedCustomEntityExpansionRemainsLiteral`                                                                                                                                                                                                                                                                                                                                                                                                                                             | An oversized entity reference stays literal without an error.                                          | `feat:xml/limit-entity-expansion-bytes` in [xml_data_formats](../spec_audit/xml_data_formats.md)                                                                                                                                             |
| `XMLParserTests.ParseXMLDeclarationMatchesExactXmlTargetCaseInsensitively`                                                                                                                                                                                                                                                                                                                                                                                                                                | `<?XML ...?>` is accepted as the XML declaration.                                                      | `feat:xml/prod-17-PITarget` in [xml_data_formats](../spec_audit/xml_data_formats.md)                                                                                                                                                         |
| `TransformParserCss.Empty`                                                                                                                                                                                                                                                                                                                                                                                                                                                                                | An empty CSS `transform` value is the identity.                                                        | `val:transform/transform-list` in [transforms_coordinates](../spec_audit/transforms_coordinates.md)                                                                                                                                          |
| `ViewBoxParser.ExtraData`, `PreserveAspectRatioParser.InvalidWhitespace`                                                                                                                                                                                                                                                                                                                                                                                                                                  | Leading or trailing white space is an error.                                                           | `feat:svg2/coords-viewbox-surrounding-whitespace`, `feat:svg2/coords-par-surrounding-whitespace` in [transforms_coordinates](../spec_audit/transforms_coordinates.md)                                                                        |
| `LayoutSystemTest.PercentageWidthHeightNoViewBox`                                                                                                                                                                                                                                                                                                                                                                                                                                                         | The default size is 512.                                                                               | `feat:svg2/coords-default-object-size-300x150` in [transforms_coordinates](../spec_audit/transforms_coordinates.md)                                                                                                                          |
| `SVGBoundingBoxTests.HiddenTextReportsAnEmptyBox`                                                                                                                                                                                                                                                                                                                                                                                                                                                         | A `text` element with `display: none` has an empty bounding box.                                       | `feat:svg2/coords-bbox-nonrendered-element-own-bbox` in [transforms_coordinates](../spec_audit/transforms_coordinates.md)                                                                                                                    |
| `StylesheetParser.ConditionalRulesWarnAndPreserveFollowingRules`, `StylesheetParser.ConditionalBlocksDoNotRegisterNestedFontFaces`                                                                                                                                                                                                                                                                                                                                                                        | `@media` and `@supports` blocks are dropped.                                                           | `feat:css-conditional-3/at-media`, `feat:css-conditional-3/at-supports` in [css_syntax_values](../spec_audit/css_syntax_values.md)                                                                                                           |
| `StylesheetParser.ConditionalImportsAreDiagnosedAndIgnored`                                                                                                                                                                                                                                                                                                                                                                                                                                               | `@import` with a media query or a `supports()` condition is discarded.                                 | `feat:css-cascade-4/at-import-media-query` in [selectors_cascade](../spec_audit/selectors_cascade.md)                                                                                                                                        |
| `VariableSubstitution.UnusedFallbackEdgesDoNotCreateCycles`                                                                                                                                                                                                                                                                                                                                                                                                                                               | A reference in an unused `var()` fallback does not make a cycle.                                       | `feat:css-variables-1/dependency-cycles` in [css_syntax_values](../spec_audit/css_syntax_values.md)                                                                                                                                          |
| `DeclarationListParser.InvalidTokens`                                                                                                                                                                                                                                                                                                                                                                                                                                                                     | The older recovery after a failed declaration.                                                         | `feat:css-syntax-3/consume-block-contents` in [css_syntax_values](../spec_audit/css_syntax_values.md)                                                                                                                                        |
| `SelectorParser.Level4StrictPseudoClassArguments`                                                                                                                                                                                                                                                                                                                                                                                                                                                         | `:hover` is a parse error.                                                                             | `feat:svg2/styling-css-pseudo-class-link` in [styling_properties](../spec_audit/styling_properties.md)                                                                                                                                       |
| `PropertyRegistry.ParsePresentationAttribute`, `PropertyRegistry.ParseErrorsAreIgnored`                                                                                                                                                                                                                                                                                                                                                                                                                   | A property stays unspecified after an invalid presentation attribute.                                  | `feat:svg2/styling-presattr-invalid-value-initial` in [styling_properties](../spec_audit/styling_properties.md); `feat:svg2/painting-presentation-attribute-invalid-value` in [painting_properties](../spec_audit/painting_properties.md)    |
| `StyleSystemTest.NegativeStrokeWidthPresentationAttributeFallsBackToInitialValue`, `StyleSystemTest.NegativeStrokeDasharrayIsIgnoredInCascade`                                                                                                                                                                                                                                                                                                                                                            | An invalid attribute takes the value of the parent.                                                    | `feat:svg2/styling-presattr-invalid-value-initial` in [styling_properties](../spec_audit/styling_properties.md); `val:stroke-width/negative`, `val:stroke-dasharray/negative` in [painting_properties](../spec_audit/painting_properties.md) |
| `PropertyRegistry.PathLengthProperty`                                                                                                                                                                                                                                                                                                                                                                                                                                                                     | `path-length: 100` is valid and `path-length: 10px` is not.                                            | `prop:path-length`, `val:path-length/<length>` in [shapes_paths](../spec_audit/shapes_paths.md)                                                                                                                                              |
| `PropertyRegistry.InlineSize`                                                                                                                                                                                                                                                                                                                                                                                                                                                                             | `inline-size` works as a presentation attribute.                                                       | `feat:svg2/styling-presattr-extra/inline-size` in [styling_properties](../spec_audit/styling_properties.md)                                                                                                                                  |
| `ColorParser.RgbErrors`, `ColorParser.FunctionNotImplemented`                                                                                                                                                                                                                                                                                                                                                                                                                                             | `rgb(1 2 3%)` is an error; `color()` is a stub error.                                                  | `val:color/rgb()-modern-mixed-number-percentage`, `val:color/color()` in [color_compositing](../spec_audit/color_compositing.md)                                                                                                             |
| `ColorParser.Lch`, `Color.Resolve`                                                                                                                                                                                                                                                                                                                                                                                                                                                                        | The percentage form of `lch()` chroma is capped; opacity multiplication truncates instead of rounding. | `feat:css-color-4/lch-chroma-clamp`, `feat:css-color-4/opacity-multiply-rounding` in [color_compositing](../spec_audit/color_compositing.md)                                                                                                 |
| `SVGParser.StyleConcatenatesTextAndCDataButRejectsElementChildren`                                                                                                                                                                                                                                                                                                                                                                                                                                        | An element child inside `style` rejects the document.                                                  | `feat:svg2/style-child-element-error` in [structure](../spec_audit/structure.md)                                                                                                                                                             |
| `RendererPublicApiTest.SecureDataSvgDoesNotExecuteExperimentalAnimation`                                                                                                                                                                                                                                                                                                                                                                                                                                  | An SVG image never animates.                                                                           | `feat:svg2/referencing-mode-image` in [structure](../spec_audit/structure.md)                                                                                                                                                                |
| resvg `structure/symbol/with-transform.svg`                                                                                                                                                                                                                                                                                                                                                                                                                                                               | `transform` on `symbol` is ignored (SVG 1.1).                                                          | `feat:svg2/symbol-transform` in [structure](../spec_audit/structure.md)                                                                                                                                                                      |
| `TextEngineTest.WrappedExplicitPositionStartsIndependentAnchorChunk`, `WrappedRelativeShiftTest.WrappedRelativeInlineShiftSurvivesFollowingLines`                                                                                                                                                                                                                                                                                                                                                         | Positioning lists act inside wrapped text.                                                             | `feat:svg2/text-list-ignored-in-auto-wrap` in [text_layout](../spec_audit/text_layout.md)                                                                                                                                                    |
| `TextEngineTest.BidiNormalInlineSizeKeepsTheExistingSimpleShapingScope`, `TextEngineTest.BidiNormalExcludedScopesKeepControlsOutOfPositionListIndices`, `TextEngineTest.RtlPreservedNewlineKeepsHebrewLinesInSourceOrder`                                                                                                                                                                                                                                                                                 | With the basic backend, wrapped, pre-formatted and some vertical text are excluded from reordering.    | `feat:svg2/text-bidi-scope-all-layouts` in [text_layout](../spec_audit/text_layout.md); `feat:uax9/application-scope` in [text_font_properties](../spec_audit/text_font_properties.md)                                                       |
| `TextEngineTest.IncompatibleAdjacentTspansDoNotLigateAcrossBoundary`                                                                                                                                                                                                                                                                                                                                                                                                                                      | Compatible adjacent spans form one ligature glyph.                                                     | `feat:svg2/text-ligature-not-across-text-nodes` in [text_layout](../spec_audit/text_layout.md)                                                                                                                                               |
| `PropertyRegistry.TextTransformSupportedSubsetRejectsUnsupportedOperations`                                                                                                                                                                                                                                                                                                                                                                                                                               | `uppercase`, `lowercase` and `capitalize` are rejected.                                                | `val:text-transform/uppercase` in [text_font_properties](../spec_audit/text_font_properties.md)                                                                                                                                              |
| `Woff2ParserTest.RejectsNonzeroReservedFieldBeforeDecompression`                                                                                                                                                                                                                                                                                                                                                                                                                                          | A nonzero reserved field is rejected.                                                                  | `feat:woff2/reserved-field` in [text_font_properties](../spec_audit/text_font_properties.md)                                                                                                                                                 |
| `CircleClipPath.StrokeBoxUsesStrokeShapeInsteadOfMiterEnvelope`, `CircleClipPath.DefaultAndStrokeBoxIncludeStrokeGeometry`                                                                                                                                                                                                                                                                                                                                                                                | `stroke-box` is the tight stroke shape.                                                                | `val:clip-path/stroke-box` in [clipping_masking](../spec_audit/clipping_masking.md)                                                                                                                                                          |
| `RendererDriverTest.DrawRejectsNestedClipOnTextChildWithoutLeakingLayerRecords`                                                                                                                                                                                                                                                                                                                                                                                                                           | A `text` child of `clipPath` with its own `clip-path` is dropped.                                      | `feat:css-masking-1/clip-path-on-clippath-child` in [clipping_masking](../spec_audit/clipping_masking.md)                                                                                                                                    |
| resvg `filters/feConvolveMatrix/divisor=0.svg`                                                                                                                                                                                                                                                                                                                                                                                                                                                            | `divisor="0"` gives transparent black.                                                                 | `val:divisor/zero-uses-default` in [filters_core](../spec_audit/filters_core.md)                                                                                                                                                             |
| `FilterSystemTest.FilterOverPrimitiveLimitIsRejectedWithoutTruncation`, `RendererRegressionTests.FilterPrimitiveLimitRefusesElementOverTheLimit`                                                                                                                                                                                                                                                                                                                                                          | A filter over the primitive limit hides the element.                                                   | `feat:filter-effects-1/implementation-limits` in [filters_core](../spec_audit/filters_core.md)                                                                                                                                               |
| `FilterGraphExecutorTest.AccountsForTurbulenceOctaveWork`, `FilterGraphExecutorTest.GaussianBlurExpandsDefaultPrimitiveSubregion`                                                                                                                                                                                                                                                                                                                                                                         | The octave budget; the expanded blur subregion.                                                        | `val:numOctaves/large`, `feat:filter-effects-1/gaussian-blur-default-subregion` in [filters_generators_lighting](../spec_audit/filters_generators_lighting.md)                                                                               |
| `SVGAnimateElement.ZeroDurationNoEffect`                                                                                                                                                                                                                                                                                                                                                                                                                                                                  | A zero `dur` has no effect instead of being ignored.                                                   | `attr:dur@animate, animateMotion, animateTransform, set` in [animation](../spec_audit/animation.md)                                                                                                                                          |
| `RendererRegressionTests.MiterClipMatchesClippedJoinPolygon`, `RendererDriverTest.MiterClipRangeBoundsIncludeTheClippedTip`, `RendererDriverTest.MiterClipRangeBoundsIncludeDiagonalReversalCorners`, `PropertyRegistry.AdditionalKeywordProperties`, `EditorAppTest.MiterClipMarqueeIncludesTheClippedTip`, `RenderElementToBitmapTest.MiterClipThumbnailIncludesTheClippedTipExtent`, `SelectionAabbTest.MiterClipSelectionBoundsIncludeTheClippedTip`; resvg `painting/stroke-linejoin/miter-clip.svg` | The removed `miter-clip` join is parsed and drawn (RC1).                                               | `val:stroke-linejoin/miter-clip` in [painting_properties](../spec_audit/painting_properties.md)                                                                                                                                              |
| `RenderingContextTest.TextPathHitTestUsesTransformedGlyphBounds`                                                                                                                                                                                                                                                                                                                                                                                                                                          | Text hits on the ink box.                                                                              | `feat:svg2/interact-hit-text-character-cells` in [interactivity_accessibility](../spec_audit/interactivity_accessibility.md)                                                                                                                 |
| `DonnerControllerTest.NestedLinksResolveToInnermost`                                                                                                                                                                                                                                                                                                                                                                                                                                                      | A nested link resolves to the inner link.                                                              | `feat:svg2/interact-a-nested-links-inert` in [interactivity_accessibility](../spec_audit/interactivity_accessibility.md)                                                                                                                     |
| `SVGParser.XLinkAttributeUnderAnotherPrefixWarnsThatItIsNotInterpreted`                                                                                                                                                                                                                                                                                                                                                                                                                                   | XLink under another prefix is not interpreted.                                                         | `feat:xml-names/xlink-namespace-matching` in [xml_data_formats](../spec_audit/xml_data_formats.md)                                                                                                                                           |
| `RendererGeodeTest.ClipEditsReachTheNextFrameOfAWarmRenderer` | `clip-rule` on the clipped element changes the clip. | `feat:css-masking-1/clip-rule-referencing-element-ignored` in [clipping_masking](../spec_audit/clipping_masking.md) |
| `Path.VerticesSkipEmptyOpenSubpathBeforeRepeatedMove` | A moveto followed by another moveto has no vertex. | `feat:svg2/zero-length-segment-markers` in [shapes_paths](../spec_audit/shapes_paths.md) |
| `SVGAnimateTransformElement.TwoNumberRotatePadsCenterY` | A two-number `rotate` value is accepted. | `val:type/rotate` in [animation](../spec_audit/animation.md) |
| `SVGStyleCascadeTests.UseWidthHeightAndSymbolMaskPatternAttributesBeatCss`, `LayoutSystemTest.NestedSvgUseAndSymbolIgnoreCssSizing`, `RendererRegressionTests.NestedSvgUseAndSymbolIgnoreCssSizingDuringRender` | CSS `x` and `y` have no effect on `symbol`. | `feat:svg2/styling-presattr/x`, `feat:svg2/styling-presattr/y` in [styling_properties](../spec_audit/styling_properties.md) |
| `AttributeParserTest.MarkerOrientTrailingDataAndInvalidLengths` | An `orient` angle followed by extra text still applies. | `attr:orient@marker` in [paint_servers_markers_images](../spec_audit/paint_servers_markers_images.md) |
| `RendererAnimationPresentation.EditedPatternWidthRestoresAuthorCascadePriority` | A style sheet `width` applies to `pattern`. | `feat:svg2/pattern-attributes-not-css` in [paint_servers_markers_images](../spec_audit/paint_servers_markers_images.md) |
| `AttributeParserTest.ExperimentalFilterInvalidNumberBranchesPreserveDefaults` | `baseFrequency` ignores an invalid second number. | `attr:baseFrequency@feTurbulence` in [filters_generators_lighting](../spec_audit/filters_generators_lighting.md) |
| `SVGParser.RootElementNotSvgFails` | A document whose root is not `svg` is rejected. | `feat:svg2-conform/svg-fragment-in-parent-xml` in [xml_data_formats](../spec_audit/xml_data_formats.md) |
| `XMLParserTests.ParseCData` | A top-level CDATA section is accepted. | `feat:xml/doc-content-after-root` in [xml_data_formats](../spec_audit/xml_data_formats.md) |
| XML parser tests that pin leniency: bare `&` kept literal, `EntitiesRecursionLimits`, `ParameterEntities`, `EntityWithNoSemicolon`, colon in processing-instruction targets                                                                                                                                                                                                                                                                                                                               | Input that XML requires rejecting is accepted.                                                         | `feat:xml/wfc-entdeclared`, `feat:xml/wfc-norecursion`, `feat:xml/wfc-PEinInternalSubset`, `feat:xml/prod-68-EntityRef`, `feat:xml-names/no-colon-in-other-names` in [xml_data_formats](../spec_audit/xml_data_formats.md)                   |

## Test Suite Work

### Coverage against the resvg suite

The coverage ledger is [test_coverage](../spec_audit/test_coverage.md). Its matrix has one row per
SVG 2 feature (148 rows) with the resvg cases that exercise it, how Donner registers them, and any
Donner corpus or unit coverage. It keeps its own TC and RC identifiers.

| Verdict                | Features | Meaning                                                                     |
| ---------------------- | -------- | --------------------------------------------------------------------------- |
| `covered`              | 64       | A resvg or Donner suite case asserts the SVG 2 behavior and Donner runs it. |
| `resvg-only-skipped`   | 2        | Only resvg cases exist, and Donner skips or renders them without comparing. |
| `needs-new-suite-case` | 68       | No portable case anywhere.                                                  |
| `removed-from-CR`      | 14       | The CR removed the feature; no case is needed.                              |

The resvg suite contains no animation, interaction, linking or focus case, and no case for
`vector-effect`, `pathLength`, `inline-size`, geometry as CSS properties, `transform-box`, `symbol`
geometry or view fragments. It cannot measure SVG 2 in those areas.

### Cases to author for the Donner SVG suite

Counts are case groups from the coverage ledger, which names each file, its CR anchor, the SVG
content and the assertion. There are 14 P1 groups, 37 P2 and 17 P3. Three of the
P2 groups (TC13, TC64 and TC121) already have a case, which leaves 34 to author.

| Suite directory                | P1 | P2 | P3 | Highest-priority cases                                                                               |
| ------------------------------ | -- | -- | -- | ---------------------------------------------------------------------------------------------------- |
| structure                      | 4  | 5  | 4  | `symbol` `x`, `y`, `width`, `height`, `refX`, `refY` and auto sizing; `use` visibility.              |
| structure/image (embedded)     | 0  | 3  | 1  | SVG image sizing; `href` precedence.                                                                 |
| shapes                         | 2  | 3  | 1  | `pathLength` on paths and on every basic shape; zero-length closed subpath caps.                     |
| geometry                       | 2  | 4  | 1  | `d` and `cx`, `cy`, `r`, `width`, `height` as CSS properties; `transform-box`; `non-scaling-stroke`. |
| painting                       | 1  | 4  | 1  | Marker `refX` keywords; `miter-clip` treated as invalid; `linearRGB` gradients.                      |
| paint-servers                  | 0  | 2  | 1  | `fr` edge cases with cited references; transparent stops.                                            |
| text                           | 3  | 6  | 3  | `inline-size` wrapping; `white-space`; `textPath` on basic shapes; `text-overflow`.                  |
| masking                        | 1  | 1  | 0  | `clip-path` basic shapes; the `fill-box` reference box.                                              |
| filters                        | 0  | 1  | 0  | `drop-shadow()` with non-pixel units (covered by resvg cases that exist).                            |
| styling                        | 0  | 3  | 1  | `@media`, selector pseudo-classes, WOFF and WOFF2 `@font-face` sources.                              |
| linking                        | 1  | 2  | 2  | `svgView()`, `view` elements and `xywh` fragments on image references.                               |
| interaction (native scenarios) | 0  | 2  | 1  | `pointer-events` values, hit testing against clip and mask, focus order.                             |
| animation                      | 0  | 1  | 1  | Secure static mode for an SVG image that contains animation.                                         |

Several features have Donner unit or renderer-golden coverage and no portable pair: `vector-effect:
non-scaling-stroke`, `pathLength` and `path-length` on `path`, `inline-size`, `symbol` geometry and
reference points, marker `refX` and `refY` keywords, basic-shape clip paths, the `text-decoration`
longhands, `foreignObject` placement and secure static mode. Promoting those scenes to SVG and PNG
pairs with independently reasoned references is the cheapest coverage gain.

### Tests named by the ledgers

Each implementation ledger ends with a "Tests to create" list: one item per finding that has no
test, with the row key, the anchor, the minimal content and the expected result. There are 685 items
in all. The `conformant-untested` column counts rows where the code matches the specification and
nothing asserts it; in [styling_properties](../spec_audit/styling_properties.md) 78 of those are
registration cross-check rows whose tests belong to the owning ledger.

| Ledger                                                                                        | Tests to create | `conformant-untested` rows |
| --------------------------------------------------------------------------------------------- | --------------- | -------------------------- |
| [structure](../spec_audit/structure.md#tests-to-create)                                       | 21              | 16                         |
| [shapes_paths](../spec_audit/shapes_paths.md#tests-to-create)                                 | 16              | 12                         |
| [text_layout](../spec_audit/text_layout.md#tests-to-create)                                   | 31              | 7                          |
| [paint_servers_markers_images](../spec_audit/paint_servers_markers_images.md#tests-to-create) | 28              | 12                         |
| [clipping_masking](../spec_audit/clipping_masking.md#tests-to-create)                         | 18              | 2                          |
| [filters_core](../spec_audit/filters_core.md#tests-to-create)                                 | 16              | 20                         |
| [filters_generators_lighting](../spec_audit/filters_generators_lighting.md#tests-to-create)   | 17              | 0                          |
| [animation](../spec_audit/animation.md#tests-to-create)                                       | 19              | 7                          |
| [interactivity_accessibility](../spec_audit/interactivity_accessibility.md#tests-to-create)   | 26              | 6                          |
| [painting_properties](../spec_audit/painting_properties.md#tests-to-create)                   | 17              | 12                         |
| [text_font_properties](../spec_audit/text_font_properties.md#tests-to-create)                 | 287             | 8                          |
| [styling_properties](../spec_audit/styling_properties.md#tests-to-create)                     | 33              | 92                         |
| [css_syntax_values](../spec_audit/css_syntax_values.md#tests-to-create)                       | 26              | 14                         |
| [selectors_cascade](../spec_audit/selectors_cascade.md#tests-to-create)                       | 21              | 4                          |
| [color_compositing](../spec_audit/color_compositing.md#tests-to-create)                       | 32              | 36                         |
| [transforms_coordinates](../spec_audit/transforms_coordinates.md#tests-to-create)             | 21              | 26                         |
| [xml_data_formats](../spec_audit/xml_data_formats.md#tests-to-create)                         | 56              | 5                          |
| **Total**                                                                                     | 685             | 279                        |

### Reference conflicts

The upstream resvg fixture stays unchanged in each case. RC1, RC2 and RC6 are open and need a Donner
case or a policy decision with a cited rationale; the others are settled. Details are in the
coverage ledger.

- **RC1 (open).** `painting/stroke-linejoin/miter-clip.svg` shows the clipped miter. The CR removed
  `miter-clip`, so the declaration is invalid. Donner passes the case because it implements the
  removed value (`val:stroke-linejoin/miter-clip` in
  [painting_properties](../spec_audit/painting_properties.md)).
- **RC2 (open).** The two `non-presentational-attribute.svg` cases expect SVG 1.1 to ignore `height`
  in `style`. In the CR it is a CSS property. Donner runs both without comparing.
- **RC3 (settled).** `painting/fill/rgb-int-int-int.svg` marks space-separated `rgb()` as undefined.
  The CR requires the CSS Color 3 syntaxes and does not forbid later ones; Donner accepts the modern
  form (`val:color/rgb()-modern` in [color_compositing](../spec_audit/color_compositing.md)),
  asserted by `ResvgUbMarkerOracleTests.CssColor4SpaceSeparatedRgb`.
- **RC4 (settled).** `paint-servers/radialGradient/fr=0.7.svg` paints a start circle containing the
  end circle by the canvas two-point rule that `fr` adopts, and Donner compares against it at
  default settings (`feat:svg2/radial-start-circle-contains-end-circle` in
  [paint_servers_markers_images](../spec_audit/paint_servers_markers_images.md)). For identical
  circles (`fr=0.5.svg`) Donner paints nothing, as the CR note and canvas say, asserted by
  `RendererRegressionTests.RadialCoincidentCirclesCurrentlyPaintNothing`; the text itself stays
  ambiguous (`feat:svg2/radial-coincident-circles`).
- **RC5 (settled).** Paint server bounding boxes on text use glyph ink extents in the references and
  glyph cells in Donner, as the CR requires (`feat:svg2/text-bbox-glyph-cells` in
  [text_layout](../spec_audit/text_layout.md)). The two cases compare against Firefox renderings on
  the CPU renderer and Donner goldens on Geode.
- **RC6 (open).** Four references have an opaque white background where Donner's canvas is
  transparent; those cases compare against Donner goldens. Both renderers return a transparent
  canvas, and the pixel comparison uses straight-alpha output with no flattening, so no test can
  detect a white backdrop either way. The CR requires an opaque white backdrop for a top-level
  standalone document and preserved opacity in every other case; the ledger rates the missing
  backdrop low for the library API and as an unmet requirement for standalone output
  (`feat:svg2-render/standalone-document-white-backdrop` in
  [color_compositing](../spec_audit/color_compositing.md)). Whether flattening in the harness would
  let the affected cases compare was not established.
- **RC7, RC8 (settled).** Text after a `textPath` continues from the end of the path, where the
  references continue from the end of the glyphs; and the `method=stretch` reference is identical to
  the `align` one. These cases compare against Donner renderings.
  `RendererPublicApiTest.TextPathStretchOnStraightPathsMatchesOrdinaryRotatedText` is the
  independent check for `stretch`.
- **RC9 (settled).** Four `drop-shadow()` references truncate fractional device offsets that Donner
  resamples; those cases compare against Donner goldens and the others against their references
  (`val:filter/drop-shadow()` in [filters_core](../spec_audit/filters_core.md)).

## Proposed Architecture

The audit introduces no runtime architecture. It adds documentation:

- This design document, which carries the summary, the baseline and the plan.
- Seventeen implementation ledgers and the coverage ledger under `docs/spec_audit/`, indexed by
  [`docs/spec_audit/README.md`](../spec_audit/README.md). Each implementation ledger has a "Specs
  read" table with dated URLs, an "Inventory" section, the matrix, "Tests to create" and
  "Unverified" sections.
- `docs/spec_audit/matrix.tsv`, one line per matrix row with ledger, key, class, impact, size and
  whether a test exists. The numbers in this document were computed from it at the time of writing
  and can be recomputed from it.

A row is identified by its ledger and key. Keys have a kind prefix: `el:` element, `attr:` attribute
(with `@element` where the row is element specific), `prop:` property, `val:` value of an attribute
or property, `feat:` feature, with the specification short name after the colon. A fix cites the
keys it closes, adds or names the test that proves the behavior, and updates the ledger rows and
`matrix.tsv` in the same change.

Four cross-cutting observations shape the plan:

- **Shared value parsers.** Several findings are one defect seen from different properties: the
  length resolution paths that pass default font metrics, the CSS declarations that accept unitless
  lengths, and the invalid presentation attribute that inherits. Fixing the shared helper closes
  each group.
- **A computed-value stage.** `var()` is substituted before parsing and math functions are evaluated
  in the shared value parsers, but there is no general computed-value step: some inherited lengths
  keep font-relative units (`feat:css-cascade-4/value-stage-computed` in
  [selectors_cascade](../spec_audit/selectors_cascade.md)), and `lab()` and `lch()` colors become
  8-bit sRGB when they are parsed. Relative units and wide-gamut colors should get one such step
  instead of a repair per property.
- **The cascade as a fold.** Declarations are folded in application order with a priority
  comparison, which gives the same winner as the cascade sort, including across layers
  (`feat:css-cascade-4/value-stage-cascaded` in
  [selectors_cascade](../spec_audit/selectors_cascade.md)). Only the winner is kept, so `revert` and
  `revert-layer`, which need the value of a lower origin or layer, do not fit the model.
- **One media evaluator.** `@media`, `@import` conditions and the `media` attribute of `style` need
  the same query parser and the same evaluation environment, and none of them has one.

## Security / Privacy

SVG, CSS, fonts and images are untrusted input. The audit touches the trust boundary in these ways.

- **A residual assertion path.** Colors that are not stored as RGB pass through a converting helper,
  with one exception by code reading: `currentcolor` on a filter primitive that has no computed
  style can reach an accessor that asserts and ends the process. Reachability is unverified
  (`feat:css-color-4/non-rgba-storage-paths` in
  [color_compositing](../spec_audit/color_compositing.md)). It needs a regression test on both
  renderers and fuzzer coverage for non-RGB computed colors.
- **Parser limits are intentional bounds.** Expanded entity output, custom entity references,
  element count, entity depth and inflated size are bounded, and indentation does not count toward
  the element bound (`feat:xml/limit-entity-expansion-bytes`,
  `feat:xml/limit-entity-substitution-count`, `feat:xml/limit-tree-nodes`,
  `feat:xml/limit-entity-depth`, `feat:svgz/gzip-detection-and-decoding` in
  [xml_data_formats](../spec_audit/xml_data_formats.md)). The one defect is that an oversized entity
  reference stays literal without a diagnostic. Changes here must keep the amplification bound.
- **External entities and external resources.** External entities are never fetched, which is the
  right posture; the gap is only that the reference text appears in output with no warning
  (`feat:xml/entity-external-not-fetched`, `feat:xml/wfc-NoExternalRefs` in
  [xml_data_formats](../spec_audit/xml_data_formats.md)). SVG documents used as images are parsed in
  secure static mode with external loads disabled (`feat:svg2/image-svg-secure-mode` in
  [paint_servers_markers_images](../spec_audit/paint_servers_markers_images.md)). Loading
  `xml-stylesheet` targets, `link` style sheets, `local()` fonts and external paint server templates
  must go through the resource-loading policy that `@import` uses; `local()` also exposes installed
  fonts and needs an explicit host opt-in.
- **Parser differentials.** Donner accepts documents that XML requires rejecting, and some render
  with different content than in a conforming parser: duplicate attributes, undeclared entities kept
  as text, an entity value that splits an element (`feat:xml/error-recovery-policy`,
  `feat:xml/wfc-uniqattspec`, `feat:xml/entity-wellformed-replacement` in
  [xml_data_formats](../spec_audit/xml_data_formats.md)). A file that a sanitizer and Donner parse
  differently is a risk for hosts that filter SVG before rendering it.
- **Limits must fail visibly.** Where a resource limit makes content disappear
  (`feat:filter-effects-1/implementation-limits` in [filters_core](../spec_audit/filters_core.md))
  or differ between renderers (the dash limits, the filter budgets and the blend fallback in
  [Renderer and Backend Disagreements](#renderer-and-backend-disagreements)), the replacement
  behavior should be defined, tested and reported through the existing diagnostics.
- **New features widen the attack surface.** `var()` substitution has cycle detection and an
  expansion bound (`feat:css-variables-1/long-variables` in
  [css_syntax_values](../spec_audit/css_syntax_values.md)), and math expressions have node and depth
  limits; media queries and nested rules need the same treatment. Stricter well-formedness checks
  run before any other validation and need fuzzing. View fragments and media fragments are
  attacker-controlled strings parsed from URLs.

## Testing and Validation

- Every fix lands with a test that fails before it. For a divergent row the test states the
  specified behavior and cites the anchor; the ledger's "Tests to create" item gives the minimal
  content.
- Rendering fixes are asserted on both renderers. A fix for a row in
  [Renderer and Backend Disagreements](#renderer-and-backend-disagreements) is not complete until
  both agree with the specification, and text fixes name the backend they cover.
- The tests in [Tests That Pin Non-Conformant Behavior](#tests-that-pin-non-conformant-behavior)
  change with the fix, and the change description says so.
- Rows established only by reading a multi-step path (the ledgers mark them "by code reading") get
  the confirming test first. If the test passes, the ledger row is corrected instead of the code.
- Renderer behavior is asserted through the Donner SVG suite cases listed above in addition to the
  resvg suite in `donner/svg/renderer/tests/resvg_test_suite.cc`. Skips and thresholds in that file
  are removed only after the focused case passes.
- Parser changes extend the existing CSS and XML fuzzers. The vendored CSS parsing corpus predates
  the current CSS Syntax text (`feat:css-syntax-3/ident-non-ascii-code-points` in
  [css_syntax_values](../spec_audit/css_syntax_values.md)), so a newer snapshot is needed before the
  block-parsing work.
- The `conformant-untested` rows are closed by adding the asserting test, not by changing code.
  Given the sampled error rate, some of those tests will fail and convert the row to a finding.

## Open Questions

Decisions the ledgers surface for the maintainer:

- **Invalid presentation attributes.** Follow the CR (the initial value applies and blocks
  inheritance) or keep ignoring the attribute, as the ledgers understand browsers to do? The ledgers
  rate the gap medium in [styling_properties](../spec_audit/styling_properties.md)
  (`feat:svg2/styling-presattr-invalid-value-initial`) and low in
  [painting_properties](../spec_audit/painting_properties.md)
  (`feat:svg2/painting-presentation-attribute-invalid-value`) and
  [css_syntax_values](../spec_audit/css_syntax_values.md)
  (`feat:svg2-types/invalid-presentation-attr-as-initial`).
- **Hidden content in clip paths.** Follow SVG 2 (a hidden element contributes) or CSS Masking (it
  does not), and make the `use` case consistent either way
  (`feat:svg2-render/visibility-hidden-in-clip` in
  [clipping_masking](../spec_audit/clipping_masking.md))?
- **Turbulence gradient setup.** Keep the SVG 1.1 form that the existing reference images and the
  resvg references encode, or follow the 2018 text, which changes all turbulence output
  (`feat:filter-effects-1/turbulence-gradient-setup` in
  [filters_generators_lighting](../spec_audit/filters_generators_lighting.md))?
- **XML strictness.** Should well-formedness violations become fatal as XML requires, stay lenient,
  or be reported as warnings (`feat:xml/error-recovery-policy` in
  [xml_data_formats](../spec_audit/xml_data_formats.md))?
- **White backdrop.** Should standalone output (the command-line tool writing an image) composite
  onto opaque white, with the library API keeping a transparent canvas
  (`feat:svg2-render/standalone-document-white-backdrop` in
  [color_compositing](../spec_audit/color_compositing.md))?
- **Default document size.** Keep the documented default of 512 or use the 300 by 150 default object
  size (`feat:svg2/coords-default-object-size-300x150` in
  [transforms_coordinates](../spec_audit/transforms_coordinates.md))?
- **Media query environment.** Which viewport and media type does a headless render evaluate
  `@media` against, and how does a host supply them (`feat:mediaqueries-4/viewport-for-svg` in
  [css_syntax_values](../spec_audit/css_syntax_values.md))?
- **`switch` selection.** Keep the normative reorder rule or follow first match as browsers do
  (`feat:svg2/switch-allowreorder-language-priority` in [structure](../spec_audit/structure.md))?
- **SVG 1.1 behaviors the resvg references encode.** `transform` on `symbol`
  (`feat:svg2/symbol-transform` in [structure](../spec_audit/structure.md)), marker orientation on
  closed subpaths (`feat:svg2/marker-orient-closed-subpath` in
  [paint_servers_markers_images](../spec_audit/paint_servers_markers_images.md)) and the legacy
  keywords in the legacy table: follow the CR and add Donner cases, or keep the reference behavior?
- **Removed join.** Does `miter-clip` stay as a documented extension
  (`val:stroke-linejoin/miter-clip` in [painting_properties](../spec_audit/painting_properties.md))?
- **Nested `svg` isolation.** Follow the CR (always an isolated group) or Compositing 1
  (`feat:svg2-render/svg-element-is-isolated-group` in
  [color_compositing](../spec_audit/color_compositing.md))?
- **SVG images in an animated host.** Should an SVG used as an image animate in secure animated mode
  (`feat:svg2/referencing-mode-image` in [structure](../spec_audit/structure.md))?
- **The basic text backend.** Should it render document-supplied fonts and shape complex scripts, or
  are those documented limits of that backend (`feat:svg2/text-font-fallback` in
  [text_layout](../spec_audit/text_layout.md))?
- **Coincident radial gradient circles.** Keep painting nothing, as the CR note and canvas say, or
  draw the gradient (`feat:svg2/radial-coincident-circles` in
  [paint_servers_markers_images](../spec_audit/paint_servers_markers_images.md))?
- **Scope decisions.** Is `mask-border` in scope (`prop:mask-border` in
  [clipping_masking](../spec_audit/clipping_masking.md))? CSS Color 5 while it is a Working Draft?
  An accessibility tree export?
- **Filter limits.** What should an over-limit filter do in place of hiding the element: render
  unfiltered, clamp, or report an error (`feat:filter-effects-1/implementation-limits` in
  [filters_core](../spec_audit/filters_core.md))?
- **Two baselines.** How should this audit and `docs/svg2_audit.md` share one baseline once the CR
  and the Editor's Draft diverge further?
