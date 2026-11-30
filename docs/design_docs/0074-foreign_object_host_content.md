# Design: `<foreignObject>` with Host-Supplied Render Targets

**Status:** Draft. Nothing is implemented yet. The implementation plan below lands the element in
reviewed stages under [#1237](https://github.com/jwmcglynn/donner/issues/1237); the decoder for the
video example needs a maintainer decision (see Open Questions).
**Author:** Not attributed
**Model:** Withheld
**Requested by:** Jeff McGlynn
**Created:** 2026-11-29
**Tracking:** [#1237](https://github.com/jwmcglynn/donner/issues/1237); shares an invalidation path
with [#2839](https://github.com/jwmcglynn/donner/issues/2839) (animated GIF in `<image>`)

## Summary

`<foreignObject>` is the SVG 2 element that reserves a rectangle in an SVG document for content
from another XML vocabulary, usually XHTML. Donner does not recognize it today: it parses to an
unknown element, its subtree never renders, and the user agent stylesheet already contains a
`foreignObject` selector that can never match.

Donner is a vector engine and does not gain an HTML layout engine. Instead, `<foreignObject>`
becomes the place where a library user embeds content it renders itself: a video frame, a camera
feed, a UI toolkit surface, a game viewport. The host binds a render target to a `foreignObject`
element through a public API. On the Geode backend that render target is a GPU texture the host
owns, and it stays GPU resident: Donner samples it directly while drawing, compositing and
presenting, with no CPU readback and no re-upload. On the TinySkia backend it is a CPU bitmap.
The document can test for the capability with
`requiredExtensions="https://donnersvg.com/extensions/RenderTarget"`, so a `<switch>` fallback
renders when the host does not provide one.

Because the content is time varying, replacing the bound frame must invalidate only the pixels of
that one element. It must never reparse the document and never run a style or layout pass. That is
the same requirement an animated GIF in `<image>` has, so this design defines one "content frame
changed" invalidation seam that both features use.

A small example program, `examples/svg_video.cc`, plays a video inside an SVG frame to demonstrate
the whole path.

## Goals

- Recognize `<foreignObject>` as a graphics element with `x`, `y`, `width` and `height`, both as
  attributes and as the SVG 2 geometry properties settable from CSS.
- Establish the element's viewport: its rectangle is the content box that host content fills, it
  is the element's object bounding box, and `overflow` decides whether content outside it is
  clipped.
- Participate in `transform`, `opacity`, `mix-blend-mode`, `clip-path`, `mask` and `filter` like any
  other graphics element, including being referenced by `feImage`.
- Disable rendering when `width` or `height` is zero, negative (invalid, so `auto`) or `auto`
  (which resolves to zero for `foreignObject`).
- Keep the element's XML children, such as XHTML, in the DOM and in the source, without rendering
  them.
- Let the host bind a render target to an element: a host-owned GPU texture on Geode, a host
  bitmap on TinySkia. With nothing bound the region paints nothing.
- Keep a bound GPU texture GPU resident through rendering, compositing and presentation.
- Evaluate `requiredExtensions` against a set of extensions the host declares, so the RenderTarget
  extension IRI passes only when the host says it supports it.
- Make a frame change invalidate only the element's own layer or region, with no document reparse
  and no style or layout pass, through a seam that `<image>` GIF playback can reuse.
- Bound every allocation a document can cause through `foreignObject` geometry, and make it
  impossible for a document to name host content.
- Ship a video example that plays a small, license-clean clip through the public API on both
  backends.

## Non-Goals

- Rendering HTML, XHTML, MathML or any other foreign vocabulary. Donner never lays out or paints
  the element's children.
- Rendering SVG-namespace children of `foreignObject`, including a nested `<svg>` reached through
  foreign content. SVG 2 makes this optional.
- Scripting, event dispatch into foreign content, focus, or accessibility tree export for it.
- A clock or media pipeline in Donner. The host decodes, selects frames and decides when to
  present; `SVGDocument::setTime` stays host driven.
- Letting documents reference host content by name, URL or any other identifier.
- Implementing animated GIF playback (#2839). This design only defines the shared seam.
- Serializing host content into exported SVG or PNG metadata. Export writes the element and its
  children as authored.

## Next Steps

- Land stage 1: element recognition, geometry, viewport and empty painting.
- Get a maintainer decision on the video decoder dependency and the test clip (Open Questions).
- Review the public API sketch below before stage 3 starts.

## Implementation Plan

Every stage is safe to merge on its own. Stages 1 and 2 change behavior only for documents that use
`foreignObject` or `requiredExtensions`; stages 3 to 5 add API that has no effect until a host
calls it; stage 6 is an example.

- [ ] Stage 1: recognize the element, reserve geometry, paint nothing.
  - [ ] Add `ElementType::ForeignObject` and `SVGForeignObjectElement` with `x`, `y`, `width`,
        `height` attributes and presentation-property mapping.
  - [ ] Resolve a missing or negative `width`/`height` to zero, so the element is not rendered
        until it has a positive size.
  - [ ] Report the rectangle as the element's object bounding box, so `objectBoundingBox` filters,
        masks and clip paths size correctly.
  - [ ] Keep children in the DOM and skip them while rendering; treat foreign-namespace children
        directly under the element as expected content.
  - [ ] Make the element an eligible `<switch>` child.
  - [ ] Parser, element, layout and rendering tests on both backends; README and spec audit rows.
- [ ] Stage 2: host-declared extensions.
  - [ ] `SVGDocument::setSupportedExtensions` and `kRenderTargetExtension`.
  - [ ] `requiredExtensions` passes when every listed IRI is declared, for `switch` children and for
        ordinary elements, and the existing empty-value behavior is kept.
  - [ ] Tests for switch fallback with and without the declaration.
- [ ] Stage 3: CPU render targets and the content-frame invalidation seam.
  - [ ] `SVGForeignObjectElement::setRenderTarget` taking a `RendererImage`; a bitmap image draws on
        TinySkia and is uploaded once per frame on Geode, charged to the document's image budget.
  - [ ] Content box mapping, `overflow` clipping, frame size validation.
  - [ ] The `ContentFrame` invalidation seam outside the style and layout dirty set, with counters
        that prove no reparse, no style pass, no layout pass and no render-tree rebuild.
- [ ] Stage 4: GPU render targets on Geode.
  - [ ] A Geode factory that wraps a host `gpu::Texture` as a `RendererTextureSnapshot`, with device
        identity, format and usage validation.
  - [ ] Draw through the element's transform, clip, mask, opacity and filter state; keep the frame
        alive until every submission that sampled it retires.
  - [ ] Readback accounting tests that require zero readbacks and zero uploads for GPU frames.
- [ ] Stage 5: layer-scoped invalidation in the compositor.
  - [ ] Publish an `Animation` compositor hint for elements with a bound render target, so they get
        their own layer.
  - [ ] Map `ContentFrame` entities to their layer and re-rasterize only that layer; tests on the
        editor's Geode lane.
- [ ] Stage 6: `examples/svg_video.cc`.
  - [ ] Add the decoder as an example-only development dependency, with its license notice.
  - [ ] Generate the test clip from Donner-rendered frames.
  - [ ] A headless test that decodes the clip, binds frames and compares rendered output with an
        independently composed expected bitmap.

## Background

SVG 2 (Embedded Content, section 12.2) defines `foreignObject` as a graphics element whose `x`,
`y`, `width` and `height` geometry properties give "the rectangular region into which the embedded
content is positioned". It is "implicitly absolutely-positioned" for CSS layout, its rectangle is
the containing block for its content, and "a value of zero for either width or height disables
rendering of the element and its embedded content". The geometry chapter resolves `auto` to zero
for `foreignObject`, so it never shrink-wraps its content, and treats a negative `width` or
`height` as invalid, which yields `auto`. Section 12.4 says the foreign content "is subject to SVG
transformations, filters, clipping, masking and compositing", and that `foreignObject` "may be used
in conjunction with the 'switch' element and the 'requiredExtensions' attribute". The spec does not
define how extension IRIs map to vocabularies, which leaves room for a Donner-defined IRI.

The SVG 2 user agent stylesheet sets `overflow: hidden` on nested `svg`, `image`, `marker`,
`pattern` and `symbol`, but not on `foreignObject`, and the rendering chapter states its initial
`overflow` is `visible`. Blink, WebKit and Gecko all add `foreignObject` to that rule in their own
user agent stylesheets. See Open Questions.

Today `requiredExtensions` is stored on every element in `ConditionalProcessingComponent`, and
`NonLanguageConditionalProcessingPasses` returns false for any non-blank value because Donner
supports no extensions. A blank value passes, matching SVG 1.1 and resvg rather than the SVG 2 CR,
which makes the empty string false; this design keeps that behavior.

`<image>` is the closest existing element: it carries `SizedElementComponent`, is drawn by the
renderer driver into its computed bounds, and its decoded pixels live on `LoadedImageComponent`
with a GPU residency cache on Geode (`GeodeResidentImage`) keyed by an image revision.
`RendererImage` already models "rendered pixels that are either a CPU bitmap or a backend texture",
and `RendererInterface::drawTextureSnapshot` already draws a backend-owned texture without readback.

## Proposed Architecture

```mermaid
flowchart LR
  subgraph Host["Host application (trusted)"]
    Decoder["Decoder or producer"] --> Frame["RendererImage frame<br/>bitmap or GPU texture"]
  end
  subgraph Doc["SVGDocument (untrusted markup)"]
    FO["foreignObject element<br/>x, y, width, height"]
    Binding["Render target binding<br/>(component on the element)"]
  end
  Frame -- "setRenderTarget(frame)" --> Binding
  Binding -- "ContentFrame mark" --> Seam["Content frame seam<br/>(no style, no layout)"]
  FO --> Layout["LayoutSystem: content box"]
  Layout --> Driver["RendererDriver"]
  Binding --> Driver
  Seam --> Compositor["Compositor: dirty one layer"]
  Driver --> TinySkia["TinySkia: draw bitmap"]
  Driver --> Geode["Geode: sample texture"]
```

### Element and geometry (stage 1)

`SVGForeignObjectElement` derives from `SVGGraphicsElement`, with tag `foreignObject`. It carries
`SizedElementComponent` and the `NoTraverseChildren` rendering behavior that `<image>` uses, so its
children are created, styled and kept in the DOM, but never instantiated for rendering. The geometry
properties parse through the shared sized-element presentation-attribute path, so `x="10"`,
`style="width: 50%"` and a stylesheet rule all work as they do for `<image>`.

Layout resolves the rectangle against the parent viewport. Unlike nested `<svg>`, a missing
`width` or `height` resolves to zero instead of the parent viewport size, and a negative resolved
value, which SVG 2 treats as invalid and therefore `auto`, also resolves to zero. Rendering skips
the element when the rectangle is empty, which already happens for every sized element.

The rectangle is the element's content box and its object bounding box, in the element's own user
space: like `<image>`, `foreignObject` adds no viewBox mapping of its own, and its `transform-box`
reference is the view box. The bounds accumulator that gives `<image>` its box includes
`foreignObject`, so an ancestor's `objectBoundingBox` filter, mask or clip path includes the
rectangle. An element with nothing bound draws nothing, and like an `<image>` without loaded pixels
its own filter does not run; once a frame is bound (stage 3) the element draws and its effects
apply to that frame.

Children: an XHTML subtree directly under `foreignObject` is the normal case, so the parser does not
warn about the foreign namespace there. SVG-namespace children are created as their own element
types (a `<rect>` stays a `<rect>`) but are not rendered because the subtree is not traversed.
`<script>` and other active content stays inert, as it is everywhere in Donner.

`<switch>` treats `foreignObject` as an eligible child, as SVG 2 lists it among the elements a
switch evaluates. Without stage 2 a `foreignObject` carrying `requiredExtensions` still fails the
test, so the common `switch` fallback pattern keeps rendering its fallback.

### Extensions (stage 2)

```cpp
namespace donner::svg {
/// Extension IRI a host declares when it binds render targets to foreignObject elements.
inline constexpr std::string_view kRenderTargetExtension =
    "https://donnersvg.com/extensions/RenderTarget";

class SVGDocument {
public:
  /// Declare the extension IRIs this host supports, for `requiredExtensions`. Defaults to none.
  void setSupportedExtensions(std::vector<RcString> extensions);
  std::vector<RcString> supportedExtensions() const;
};
}  // namespace donner::svg
```

`requiredExtensions` is a whitespace-separated list. It passes when every token equals, byte for
byte, an IRI the host declared; an unknown token fails. The blank value keeps passing. The set is
document state, like `setUserLanguages`, and changing it invalidates the render tree the same way.
Donner never declares an extension on the host's behalf, even when a render target is bound: the
host knows whether it will provide content, and a document that tests for the extension should see
the host's answer.

### Host content API (stages 3 and 4)

```cpp
namespace donner::svg {
class SVGForeignObjectElement : public SVGGraphicsElement {
public:
  // Geometry: x(), y(), width(), height() and setters, as on SVGImageElement.

  /**
   * Bind the frame shown in this element's content box, replacing any previous frame. An empty
   * image clears the binding. The frame fills the content box (object-fit: fill).
   */
  void setRenderTarget(RendererImage frame);
  /// Remove the bound frame; the element paints nothing.
  void clearRenderTarget();
  /// Whether a frame is bound.
  bool hasRenderTarget() const;
};
}  // namespace donner::svg

namespace donner::geode {
/**
 * Wrap a host-owned texture as a frame for SVGForeignObjectElement::setRenderTarget. The texture
 * must belong to \p device, be RGBA8 with premultiplied alpha, and allow texture binding. The
 * returned snapshot keeps \p texture alive until the last frame that sampled it has retired.
 */
std::shared_ptr<const svg::RendererTextureSnapshot> WrapHostTexture(
    GeodeDevice& device, gpu::Texture texture, Vector2i dimensions);
}  // namespace donner::geode
```

The frame type is the existing `RendererImage`: either a CPU `RendererBitmap` or a
`RendererTextureSnapshot`. Reusing it keeps one vocabulary for "pixels that may be on the GPU" and
lets a host bind the output of another Donner render as content. The public API names only DOM
elements and renderer value types; no ECS concept appears.

Push, not pull. The host pushes each new frame with `setRenderTarget`. Donner never calls into host
code while it holds document access, the same rule animation events follow. The binding is a
component on the element holding a shared reference to the frame, captured once at the start of a
draw so a frame samples one consistent image even if the host binds a newer one on another thread.
Binding is a document write and goes through the document's normal mutation access, so it is safe
under `ThreadingMode::ConcurrentDom`.

Lifetime. Donner holds a reference to each frame until the work that sampled it completes. On
TinySkia that is the end of the draw. On Geode a texture frame is parked with the frame's handle
retirement and released at the first frame boundary that no open submission precedes, the same
rule `GeodeImageResidency` follows for decoded images. A host that recycles textures through a pool
reuses a texture once its own reference is the only one left.

Drawing. The renderer driver draws a bound frame after the element's transform, viewport, isolated
layer, mask, clip and filter state are pushed, mapping the frame's pixel rectangle onto the content
box. When `overflow` hides content the content box is pushed as a clip around the draw only, as
`<image>` does, so the element's own filter output is not clipped by its viewport. With fill mapping
the content never extends past the box; the clip matters when a later fit mode or a filter kernel
reaches outside it.

| Frame form  | TinySkia                                   | Geode                                              |
| ----------- | ------------------------------------------ | -------------------------------------------------- |
| CPU bitmap  | Drawn directly through the image path.     | Uploaded once per bound frame, then sampled.       |
| GPU texture | Paints nothing; counted as a skipped draw. | Sampled directly; no readback, no upload.          |

A Geode texture frame from a different device paints nothing and is counted. A CPU bitmap on Geode
is a CPU-authored asset, which the GPU data path rules allow; its upload is charged to the document's
image byte budget and replaced, not accumulated, when the next frame is bound.

### Content-frame invalidation (stages 3 and 5)

Binding a frame changes no input of style, layout, shape, text, paint servers, shadow trees or
filter graphs. It changes only the pixels one render instance draws. The binding therefore never
marks the element with the style or layout dirty flags. It records the entity in a per-document
content-changed set instead.

- Whole-frame rendering (the default `Renderer` path) redraws every instance from the retained
  render tree each frame and reads the binding at draw time, so it needs no style, layout or
  render-tree work. The retained-update planner sees an empty dirty set and keeps the render tree.
  The binding still advances the document's change counter, so a host or the editor's render
  scheduler that skips unchanged documents knows to draw again.
- The compositor (stage 5) publishes a `HintSource::Animation` hint for every element with a bound
  frame, so the element is promoted to its own layer the first time it is bound. Each frame, the
  compositor maps the content-changed set to the layers that contain those entities and
  re-rasterizes only them; on Geode that re-raster samples the host texture into the layer, which
  stays GPU resident. Tiles and layers that do not contain the element are untouched.
- The first binding and clearing a binding change layer assignment, which is a compositing change,
  not a style change.

The same seam covers #2839: when document time selects a new GIF frame, the image's frame selection
records the `<image>` entity in the content-changed set and the same layer path redraws it. That
issue owns the decoding and timing work.

Enforcement. A test target counts, across a sequence of frame bindings on a document with other
content: XML reparses (zero), style passes (zero), layout recomputations (zero), render-tree
rebuilds (zero), and on the compositor lane the layers re-rasterized (exactly the bound element's
layer). These are assertions in ordinary CI tests, not diagnostic flags.

## Security / Privacy

Trust boundary: the document is untrusted markup; the host and the frames it binds are trusted
input. The threats are a document forcing unbounded allocation through geometry, a document
reaching host content it was not given, and malformed host frames.

- No geometry-driven allocation. Donner never allocates a buffer sized by `foreignObject` geometry
  for content: the host owns content buffers and Donner samples them, scaled, into the content box.
  The only document-driven allocations are the ones any element can already cause (isolated layers,
  filter and mask surfaces, compositor layers), and those stay under the existing
  `RendererSurfaceBudget`, filter preparation budget and compositor layer limits. A ten-million
  pixel `width` on `foreignObject` costs the same as on `<rect>`.
- No identifiers. A document cannot name, enumerate or guess host content. The only link between
  host content and a document is the host calling `setRenderTarget` on an element it chose, for
  example by id, so content reaches exactly the elements and documents the host bound. Bindings are
  not serialized and are dropped with the element.
- Content reach. Host content is visible to whatever the document does with that element's
  rendering, including filters, masks, `feImage` references and `<use>` of an ancestor. That is the
  expected meaning of embedding; the rendered output belongs to the host. A `<use>` instance of a
  bound `foreignObject` draws the same frame. Hosts that must not expose content to document
  effects should bind it only into documents they author.
- Frame validation. A bound frame must have positive dimensions no larger than the image decode
  limit (16384 pixels per side), a row stride that covers its width, and on Geode an RGBA8
  premultiplied format, texture-binding usage and the drawing device. Anything else paints nothing
  and increments a counter; it never aborts the frame.
- Parser. Foreign children are ordinary XML subtrees, charged to the existing element-count and
  depth caps; the parser fuzzer corpus gains `foreignObject` seeds with XHTML, nested `svg` and
  hostile geometry.
- Secure static mode keeps the element and its bindings; it changes nothing about host-trusted
  content.

## Testing and Validation

- Parser and element tests: type, tag, geometry defaults, attribute and CSS geometry, percentages,
  negative and zero sizes, DOM creation and setters, children retained, no namespace warning for
  XHTML children, `<script>` inert.
- Layout tests: computed bounds, `auto` to zero, object bounding box used by an `objectBoundingBox`
  filter region.
- Rendering tests on TinySkia and Geode (`donner_cc_test` variants): a `foreignObject` with no
  binding paints nothing under a transform, opacity, mask and filter; an eligible `<switch>` child.
- Stage 2: switch fallback with and without the declared extension, multi-token lists, unknown
  tokens.
- Stages 3 and 4: pixel tests through `CompareBitmapToBitmap` with `PixelmatchIdentityParams`
  against an independently composed expected bitmap (the frame placed at integer device offsets at
  1:1 scale); Geode readback and upload accounting asserts zero for texture frames; device-mismatch
  and invalid-frame tests; lifetime tests that the host's texture reference is released only after
  retirement.
- Invalidation counters as described above, on both the whole-frame and compositor paths.
- Stage 6: the example runs as a test that decodes the committed clip, checks frame count and size,
  and compares one rendered frame with an expected bitmap composed from the same decoded pixels.

No resvg suite case covers `foreignObject`; Donner suite cases cover the element instead.

## Video Example

`examples/svg_video.cc` loads an SVG with a decorative frame around a `foreignObject`, binds decoded
video frames to it and renders. Headless mode writes PNGs and is the test; with `--config=geode`
and a window it plays in a GLFW window through the host texture path, uploading each decoded frame
into the host's own texture (host work, outside Donner's render path) before binding it.

Decoder evaluation, against the constraints: example-only, permissive license, hermetic through
Bazel with a released version and checksum, and a small license-clean clip.

| Option                | License      | Bazel pin                                  | Notes                                                                                   |
| --------------------- | ------------ | ------------------------------------------ | --------------------------------------------------------------------------------------- |
| dav1d (AV1)           | BSD-2-Clause | BCR module `dav1d` 1.5.4, release tarball  | C only, no assembler or Perl in the BCR build, decode only. Recommended.                |
| pl_mpeg (MPEG-1)      | MIT          | None: the project publishes no tags        | Single header and simplest code, but only commit pins are possible.                     |
| libwebp (anim. WebP)  | BSD-3-Clause | BCR module `libwebp` 1.6.0                 | Encoder and decoder, so the clip can be generated inside Bazel; an animation format.    |
| libvpx (VP8/VP9)      | BSD-3-Clause | BCR module, only `bcr.beta` versions       | Encoder and decoder, but pulls NASM and Perl toolchains.                                |
| libaom (AV1)          | BSD-2-Clause | BCR module `aom` 3.13.3                    | Encoder and decoder, but pulls NASM, Perl, Highway, libyuv and libwebm.                 |

Recommendation: dav1d 1.5.4 from the Bazel Central Registry, declared with
`dev_dependency = True` in the root module and in `examples/MODULE.bazel`, used only by the example
target. It is a real video codec, the smallest dependency graph of the options with a released
version, and the BCR entry supplies the archive checksum. The example reads the IVF container, which
is a fixed 32-byte header followed by 12-byte frame headers, with bounds-checked parsing in the
example itself.

The clip: an SVG animation authored for the example, rendered frame by frame with Donner at 320 by
180, then encoded once to AV1 in IVF by a script in `examples/` that records the exact encoder
command and settings. The committed clip is Donner-rendered content, so it carries no third-party
media license, and it should stay under about 200 KB. Because no AV1 encoder in the registry is
practical as a dependency, the encoding step is a documented offline step rather than a Bazel
action; the decode, render and test steps are hermetic.

Size and dependency guards: the editor binary and the Wasm targets must not depend on the decoder;
an existing configured dependency audit gains `dav1d` as a forbidden dependency of `editor_binary`
and the Wasm bundles, so the size budgets cannot regress through this example.

## Alternatives Considered

- Pull-based content sources, where Donner asks a host callback for the current frame while
  drawing. Rejected: it runs host code under document access and hides invalidation; push binding
  makes every change an explicit document write.
- A document-level registry of named render targets that markup references, for example through an
  attribute. Rejected: it gives documents an identifier namespace to guess and couples markup to host
  setup. Hosts already find elements by id.
- A Donner-owned texture the host renders into. Rejected for the first version: it makes Donner
  allocate host-sized GPU memory and own the producer synchronization. A host that wants this can
  bind the output of a Donner render, which is already a `RendererImage`.
- Rendering XHTML children with a minimal text layout. Out of scope; it would be an HTML engine in
  miniature.

## Open Questions

- Decoder and clip (needs maintainer sign-off): adopt dav1d 1.5.4 and commit a small AV1 clip
  encoded offline from Donner-rendered frames? The fully hermetic alternative is animated WebP
  through libwebp, which generates the clip inside Bazel but is an animation format rather than a
  video codec. pl_mpeg would need an exception to the release-pin rule.
- `overflow` default: follow the SVG 2 CR (`visible`, no user agent rule) or the browsers
  (`overflow: hidden` in their user agent stylesheets)? It has no visible effect until a fit mode
  other than fill exists. Stage 1 follows the CR.
- Fit modes: fill only, or also a host-chosen `PreserveAspectRatio` per binding? The CSS
  `object-fit` property does not apply to `foreignObject` content in SVG 2.
- Content resolution: should the renderer report the device-pixel size at which each bound element
  was last drawn, so a host can decode or render at matching resolution?
- `RendererImage` currently lives with the renderer interface. If the element library cannot depend
  on it, the frame type moves to a small leaf library that both use.
- References into a `foreignObject` subtree (a gradient defined inside it, for example) keep their
  current resolution behavior; browsers differ here, and no stage changes it.

## Future Work

- [ ] Report drawn device size per bound element for resolution matching.
- [ ] Optional fit modes for host content.
- [ ] Hit testing that reports the element-local point inside a bound element, so hosts can route
      input to their content.
