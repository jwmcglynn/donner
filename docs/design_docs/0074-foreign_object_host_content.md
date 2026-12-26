# Design: `<foreignObject>` with Host-Supplied Render Targets

**Status:** Draft. The element lands in reviewed stages under
[#1237](https://github.com/jwmcglynn/donner/issues/1237), and the implementation plan checklist
records which stages are on `main`.
**Author:** Not attributed
**Model:** Withheld
**Requested by:** Jeff McGlynn
**Created:** 2026-11-29
**Tracking:** [#1237](https://github.com/jwmcglynn/donner/issues/1237); shares an invalidation path
with [#2839](https://github.com/jwmcglynn/donner/issues/2839) (animated GIF in `<image>`)

## Summary

`<foreignObject>` is the SVG 2 element that reserves a rectangle in an SVG document for content from
another XML vocabulary, usually XHTML. Donner is a vector engine and does not lay out that content.
Instead, `<foreignObject>` is the place where a library user embeds content it renders itself: a
video frame, a camera feed, a UI toolkit surface, a game viewport. The host binds a render target to
a `foreignObject` element through a public API. On the Geode backend that render target is a GPU
texture the host owns, and it stays GPU resident: Donner samples it directly while drawing,
compositing and presenting, with no CPU readback and no re-upload. On the TinySkia backend it is a
CPU bitmap. The document can test for the capability with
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
- Make a frame change redraw only the segments and layers that draw the element, with no document
  reparse and no style, layout or render-tree pass, through a seam that `<image>` GIF playback can
  reuse.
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

- All planned stages are implemented. See Future Work for follow-ups.

## Implementation Plan

Every stage is safe to merge on its own. Stages 1 and 2 change behavior only for documents that use
`foreignObject` or `requiredExtensions`; stages 3 and 4 add API that has no effect until a host
calls it; stage 5 changes only how much the compositor redraws; stage 6 is an example.

Stage 3 is safe without stage 5 because the compositor already redraws a bound frame correctly
through its existing dirty path: a content-frame mark is not a pure-position change, so the frame
takes the compositor's slow path, preparation does no render-tree work for the mark, and the
compositor re-rasterizes the segments and layers that draw the element. Under the single-consumer
contract described below, no stage leaves the compositor showing a stale frame; stage 5 only
reduces how much it re-rasterizes.

Each stage merges independently of this document; a stage PR ticks its boxes once this document
is on `main`.

- [x] Stage 1: recognize the element, reserve geometry, paint nothing.
  - [x] Add `ElementType::ForeignObject` and `SVGForeignObjectElement` with `x`, `y`, `width`,
        `height` attributes and presentation-property mapping.
  - [x] Resolve a missing or negative `width`/`height` to zero, so the element is not rendered
        until it has a positive size.
  - [x] Report the rectangle as the element's object bounding box, so `objectBoundingBox` filters,
        masks and clip paths size correctly, and keep the children out of every bounding box and
        painted-bounds estimate.
  - [x] Keep children in the DOM and skip them while rendering; treat foreign-namespace children
        directly under the element as expected content.
  - [x] Make the element an eligible `<switch>` child.
  - [x] Parser, element, layout and rendering tests on both backends; README and spec audit rows.
- [x] Stage 2: host-declared extensions.
  - [x] `SVGDocument::setSupportedExtensions` and `kRenderTargetExtension`.
  - [x] `requiredExtensions` passes when every listed IRI is declared, for `switch` children and for
        ordinary elements, and the existing empty-value behavior is kept.
  - [x] Tests for switch fallback with and without the declaration.
- [x] Stage 3: CPU render targets, the content-frame mark and its lifecycle, painted bounds, hit
      testing, and compositor correctness through its existing dirty path.
  - [x] `SVGForeignObjectElement::setRenderTarget`, `clearRenderTarget` and `hasRenderTarget`
        taking a `RendererImage`; a bitmap frame draws on TinySkia and is uploaded once per bound
        frame on Geode; a texture frame paints nothing and is counted. Bound CPU frames are charged
        to the document's decoded-image budget through a non-latching reservation.
  - [x] Content box mapping (fill), `overflow` clipping for `hidden` and `scroll`, frame
        validation.
  - [x] The `DirtyFlagsComponent::ContentFrame` mark and its lifecycle, and the counters that prove
        no reparse, no style pass, no layout pass and no render-tree rebuild.
  - [x] A bound element contributes its content box to painted-bounds estimation and to hit
        testing.
  - [x] Compositor correctness: a new frame reaches the composited output through the compositor's
        existing dirty path, redrawing only the segments and layers that draw the element.
- [x] Stage 4: GPU texture frames on Geode.
  - [x] `geode::WrapHostTexture` with device identity, format and usage validation and the retire
        signal described below.
  - [x] Draw through the element's transform, clip, mask, opacity and filter state; retire the frame
        only after every submission that sampled it completes, and on device loss.
  - [x] Lifetime tests that `onRetired` fires exactly once for a frame replaced or cleared before
        any draw, a wrapped frame never bound and then dropped, a bound element removed from the
        DOM, a document destroyed with frames bound, renderer teardown, device teardown and device
        loss; and callback reentrancy tests.
  - [x] Readback accounting tests that require zero readbacks and zero uploads for GPU frames,
        including when the compositor re-rasterizes the segment or layer that draws one, counted
        for every renderer on the device.
- [x] Stage 5: compositor performance for bound frames.
  - [x] Publish a `HintSource::Animation` compositor hint for every element with a bound frame, so
        the element is promoted to its own layer.
  - [x] A per-layer fast path for content-frame marks on a promoted root, so a new frame
        re-rasterizes only that layer without the slow path's preparation.
- [x] Stage 6: `examples/svg_video.cc`.
  - [x] Add the decoder as an example-only development dependency, with its license notice.
  - [x] Generate the test clip from Donner-rendered frames.
  - [x] A headless test that decodes the clip, binds frames and compares rendered output with an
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

`requiredExtensions` is stored on every element in `ConditionalProcessingComponent`. A non-empty
value passes when the host has declared every IRI it lists with
`SVGDocument::setSupportedExtensions`, and fails otherwise. A blank value passes, matching SVG 1.1
and resvg rather than the SVG 2 CR, which makes the empty string false; this design keeps that
behavior.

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
  Seam --> Compositor["Compositor: redraw what draws it"]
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
`foreignObject` and stops there, as it does at every element that draws without its children, so
an ancestor's `objectBoundingBox` filter, mask or clip path includes the rectangle and never the
children. The renderer's painted-bounds estimate treats an element with nothing bound as drawing
nothing, and a bound element as drawing its rectangle.

With nothing bound the element draws no content, but its effects still apply to that empty source:
its own filter runs, so a generating primitive such as `feFlood` paints the filter region, and an
`objectBoundingBox` clip path clips that output to the rectangle. Once a frame is bound (stage 3)
the element draws it and its transform, opacity, filter, clip path and mask apply to it, as do the
masks of its ancestors. An element's own mask sizes against the rectangle like its filter, because
an element that hosts the content of its own mask keeps its authored size.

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
   * image, one without pixels or with a zero or negative size, clears the binding. The frame fills
   * the content box.
   *
   * @return False, leaving the previous binding, when the frame is invalid or a CPU frame would
   *   exceed the document's decoded-image budget.
   */
  bool setRenderTarget(RendererImage frame);
  /// Remove the bound frame; the element paints nothing.
  void clearRenderTarget();
  /// Whether a frame is bound.
  bool hasRenderTarget() const;
};
}  // namespace donner::svg

namespace donner::geode {
/// Thread-safe retirement state of a host texture lent to Donner.
class HostTextureLease {
public:
  /// True once Donner will never sample the texture again. Any thread may ask.
  bool retired() const;
  /// The texture handle, once, after retirement; a null handle before it or on a second call.
  gpu::Texture reclaimTexture();
};

/// A host texture wrapped for binding, and the lease that reports its retirement.
struct HostTextureFrame {
  svg::RendererImage frame;                 //!< Pass to setRenderTarget.
  std::shared_ptr<HostTextureLease> lease;  //!< Query, keep, or reclaim the texture from.
};

/**
 * Wrap a host-owned texture as a frame for SVGForeignObjectElement::setRenderTarget. The handle
 * moves into the frame. The texture must be one \p device allocated, RGBA8 with premultiplied
 * alpha and one sample, allow sampling, and be at least \p dimensions large.
 *
 * @param onRetired Called exactly once when Donner will never sample the texture again, on the
 *   device's thread, from GeodeDevice::processHostTextureRetirements or the device's teardown.
 *   Donner holds no document access when it runs it.
 */
HostTextureFrame WrapHostTexture(GeodeDevice& device, gpu::Texture texture, Vector2i dimensions,
                                 std::function<void()> onRetired = {});
}  // namespace donner::geode

namespace donner::geode {
class GeodeDevice {
public:
  /// Retires the lent textures nothing samples any more and runs the callbacks of every lease
  /// retired so far. Never waits on the GPU.
  void processHostTextureRetirements();
};
}  // namespace donner::geode
```

The frame type is the existing `RendererImage`: either a CPU `RendererBitmap` or a
`RendererTextureSnapshot`. Reusing it keeps one vocabulary for "pixels that may be on the GPU" and
lets a host bind the output of another Donner render as content. The public API names only DOM
elements and renderer value types; no ECS concept appears. `RendererImage` and its pixel types live
in the leaf header `donner/svg/renderer/RendererImage.h`, so the element library can name them
without depending on the renderer interface, whose compile inputs vary with the text tier.

Push, not pull. The host pushes each new frame with `setRenderTarget`. Donner never calls into host
code while it holds document access, the same rule animation events follow. The binding is a
component on the element holding a shared reference to the frame, captured once at the start of a
draw so a frame samples one consistent image even if the host binds a newer one on another thread.
Binding is a document write and goes through the document's normal mutation access, so it is safe
under `ThreadingMode::ConcurrentDom`. A draw recorded for replay there does not sample texture
frames: they paint nothing in it and are counted, as on TinySkia.

Ownership. The texture handle moves into the frame, because `gpu::Texture` is a move-only owning
handle. When the lease retires, `HostTextureLease::reclaimTexture()` returns the handle once, so a
host can write it again and wrap it for a later frame. A handle reclaimed after its device was lost
or torn down names nothing usable.

Lifetime. Donner holds each frame until the work that sampled it completes. On TinySkia that is the
end of the draw: the binding holds the frame, and the renderer keeps no copy of its pixels after the
draw. On Geode a released texture frame is fenced to the device's last submission when the device
next processes retirements, and retires once that submission has completed. Retirement is
signalled explicitly, not through reference counts: `HostTextureLease::retired()` becomes true and
`onRetired` runs once, from `GeodeDevice::processHostTextureRetirements`, which
`RendererGeode::drawDocument` calls after each draw; a host that composites without `drawDocument`
calls it between frames. Retirement never waits on the GPU, and renderer teardown and compositor
frames neither wait for it nor run callbacks. A frame that is replaced or cleared before any draw
sampled it retires once the submissions made before its release complete, which can be a later
retirement pass than the next. A host that recycles textures through a pool reuses a texture only
after its lease reports retirement.

`onRetired` fires exactly once in every lifetime, including teardown: when a wrapped frame is never
bound and its last reference is dropped; when a bound element is removed from the DOM; when the
document is destroyed with frames still bound; and when the device is torn down, in which case
every frame retires during that teardown, after its queue is idle and before its handles are
released. A renderer's teardown releases its frames without waiting; their leases retire at the
device's next retirement pass, or at the device's teardown when the renderer held the last
reference to the device.

Donner holds no document access when it runs a callback. A callback may reclaim, write and wrap
the texture again, bind the next frame (taking document access itself), and drop the renderer or
its last reference to the device. It must not block on other threads, process retirements or draw
a document, or use the device during that device's teardown.

Scope. The first version of `WrapHostTexture` supports native Geode hosts, called on the thread
that owns the GPU device. Texture objects never cross threads or workers: GPU composition stays
GPU resident with one device owner, and workers carry only commands and resource identities. The
browser and Wasm editor path, where the application thread owns the device and raster workers
dispatch commands, is out of scope until it is designed; there, a frame would need a resource
identity owned by the device thread rather than a transported texture. WebAssembly builds refuse
every host texture: the frame paints nothing and is counted. A frame belongs to the `GeodeDevice`
context that wrapped it. Contexts never share a runtime device, so a renderer on any other context
paints nothing for it and counts it.

Ordering. The host finishes writing a texture before binding it: its writes, through
`gpu::Device::writeTexture` or its own encoders, are submitted to the same device's queue before
the `setRenderTarget` call, and Donner's sampling submissions follow on that queue, so queue order
makes the writes visible. The host does not write a bound texture again until its lease reports
retirement; a new frame goes into another texture. Textures shared across devices or queues are
not supported.

Device loss. Frames belong to the device that created them. When that device is lost or replaced,
Donner stops sampling its frames, retires every one of them (their `onRetired` callbacks run), and
the elements paint nothing until the host binds frames made on the new device. The binding stays
on the element, so `hasRenderTarget()` is unchanged; a frame from a device other than the drawing
device paints nothing and is counted, the same check that rejects a mismatched device at any time.

Drawing. The renderer driver draws a bound frame after the element's transform, viewport, isolated
layer, mask, clip and filter state are pushed, mapping the frame's pixel rectangle onto the content
box. When the computed `overflow` is `hidden` or `scroll` the content box is pushed as a clip
around the draw only, so the element's own filter output is not clipped by its viewport. With fill
mapping the content never extends past the box; the clip matters when a later fit mode or a filter
kernel reaches outside it.

| Frame form  | TinySkia                            | Geode                                        |
| ----------- | ----------------------------------- | -------------------------------------------- |
| CPU bitmap  | Drawn through the image path.       | Uploaded once per bound frame, then sampled. |
| GPU texture | Paints nothing; counted as skipped. | Sampled directly; no readback, no upload.    |

A CPU bitmap on Geode is a CPU-authored asset, which the GPU data path rules allow; its upload is
charged to the document's resident image bytes and replaced, not accumulated, when the next frame is
bound. A CPU frame is kept with straight alpha, converted once when bound if needed. Every bound
CPU frame also holds a reservation against the document's decoded-image budget
(`DocumentResourceFamilyBudget::Kind::DecodedImage`, the budget decoded `<image>` pixels use), so
the total bytes of CPU frames bound in one document are capped; a binding that would exceed it is
refused and the previous frame stays bound. The reservation is taken with
`DocumentResourceFamilyBudget::tryReserve` (through `DecodedImageReservation::TryCreate`), which
checks and charges under one lock and does not latch the family budget on a refusal: a refused
frame does not refuse later image decodes and bindings, and two documents of one family reserving
from different threads cannot both pass the check. A replacement holds both reservations until the
previous frame is released, so a frame larger than the room left beside the bound frame is
refused. The budget is shared: bound frames and decoded `<image>`
pixels in the same document family draw from one allowance, so a host that binds large frames
leaves less room for images, and an image-heavy document can refuse a frame. A separate host-content
budget would avoid that coupling but would let a host bypass the document's memory cap.

### Content-frame invalidation (stage 3)

Binding a frame changes no input of style, layout, shape, text, paint servers, shadow trees or
filter graphs. It changes only the pixels that the instances drawing the element draw. The binding
therefore marks the element with `DirtyFlagsComponent::ContentFrame` and no style or layout flag,
and advances the document revision, so a host or a render scheduler that skips unchanged documents
knows to draw again. `DirtyFlagsComponent::All`, which edits that may change anything mark, leaves
the flag out.

Mark lifecycle:

- Render-tree preparation sets the mark aside while it prepares and puts it back afterwards, so the
  mark causes no style, layout or render-tree work. A preparation for a hit test or a bounds query
  therefore leaves the mark in place and does no work for it.
- The drawing preparation (`RendererUtils::prepareDocumentForRendering`) and the reference
  invalidation a compositor runs before reading its dirty set move the mark onto what draws the
  element. The `<use>` copies of the element in paint order keep the mark, following chains of
  `<use>`. An element that draws a marked element through the content of its mask, clip path,
  pattern or marker, or through `feImage`, is marked as redrawing referenced content, which is a
  retained update of that element. The mark is dropped from entities without a render instance,
  such as an element inside `<defs>`.
- The first drawing preparation after a binding consumes the mark. This is a single-consumer
  contract: a host draws the document with one change-tracking renderer between bindings. Drawing it
  first through another renderer, for example `Renderer::draw` for a screenshot, consumes the mark,
  and a compositor drawing afterwards keeps showing the previous frame until something else changes.
- The entities that carry the mark after reference invalidation are the content-changed set.

Whole-frame rendering (the default `Renderer` path) redraws every instance from the retained render
tree each frame and reads the binding at draw time, so it needs no preparation work for the mark.

The compositor reads the content-changed set in the dirty snapshot it takes before preparation. A
content-frame mark is not a pure-position change, so the frame takes the compositor's slow path:
preparation does no render-tree work for the mark, and the compositor re-rasterizes only the
segments and layers that contain the marked instances and hosts. Layers and segments that do not
draw the element keep their rasters. Nothing promotes a bound element to its own layer and no
`HintSource::Animation` hint is published; that and a per-layer fast path for content frames are
stage 5. A binding on an element of a sub-document, such as an SVG document loaded by `<image>`, is
not seen by the parent document's compositor.

The same seam covers #2839: when document time selects a new GIF frame, the image's frame selection
marks the `<image>` entity and the same path redraws it. That issue owns the decoding and timing
work.

Enforcement, in ordinary CI tests on the TinySkia and Geode variants:

- `//donner/svg/renderer/tests:foreign_object_invalidation_tests` counts the work across a
  sequence of frame bindings on a document with other content: reparses by the source version and
  the document root entity (unchanged), style passes by the cascade's elements-cascaded counter
  (zero), layout recomputations by observing every creation or replacement of the computed sized
  element and transform components (zero), and render-tree rebuilds by the full-rebuild,
  retained-update and instance-rebuild counters (zero). It also checks that hit tests between a
  binding and the next draw do no work, that the first draw consumes the mark, and that structural
  edits mark no content frame.
- `//donner/svg/renderer/tests:foreign_object_compositor_tests` drives `CompositorController` and
  compares each composited frame after a new binding with a full render: the element in a static
  segment and in its own layer, `<use>` copies in another segment or layer and through a `<use>`
  chain, the element only in `<defs>`, and pattern, mask, marker and `feImage` content, including a
  pattern or marker of a `<defs>` element drawn through `<use>`. One case asserts through the
  segment and layer inspector rows that segments and layers that do not draw the element keep their
  generation and raster count. On Geode the compositor draws user-space mask content differently
  from a full render even with nothing bound
  ([#2887](https://github.com/jwmcglynn/donner/issues/2887)), so the
  mask case compares with a fresh compositor's frame instead. An ordinary edit followed by a hit
  test before the next frame still reaches the composited output, but
  `SVGDocument::hasPendingRenderInvalidation()` reports it as handled after the hit test
  ([#2888](https://github.com/jwmcglynn/donner/issues/2888)); a binding stays pending.

## Security / Privacy

Trust boundary: the document is untrusted markup; the host and the frames it binds are trusted
input. The threats are a document forcing unbounded allocation through geometry, a document
reaching host content it was not given, and malformed host frames.

- No geometry-driven allocation. Donner never allocates a buffer sized by `foreignObject` geometry
  for content: the host owns content buffers and Donner samples them, scaled, into the content box.
  The only document-driven allocations are the ones any element can already cause (isolated layers,
  filter and mask surfaces, compositor layers), and those stay under the existing
  `RendererSurfaceBudget`, filter preparation budget and compositor layer limits. A ten-million
  pixel `width` on `foreignObject` costs the same as on `<rect>`. The target
  `//donner/svg/renderer/tests:foreign_object_resource_limit_tests` (stage 3) asserts that a bound
  frame under extreme geometry reaches the same `RendererResourceStats` surfaces as a `rect` of that
  geometry, and covers frame validation and the CPU byte cap.
- No identifiers. A document cannot name, enumerate or guess host content. The only link between
  host content and a document is the host calling `setRenderTarget` on an element it chose, for
  example by id, so content reaches exactly the elements and documents the host bound. Bindings are
  not serialized and are dropped with the element. The absence of a naming mechanism is a property
  of the API rather than of a code path, so no test can prove it; the target
  `//donner/svg/renderer/tests:foreign_object_render_target_tests` (stage 3) asserts the observable
  parts: serialization and document cloning drop bindings, and a frame bound in one document never
  renders in another. Keeping the API free of document-visible handles is a review rule.
- Content reach. Host content is visible to whatever the document does with that element's
  rendering, including filters, masks, `feImage` references and `<use>` of an ancestor. That is the
  expected meaning of embedding; the rendered output belongs to the host. A `<use>` instance of a
  bound `foreignObject` draws the same frame. Hosts that must not expose content to document
  effects should bind it only into documents they author.
- Frame validation. A bound frame must have positive dimensions no larger than the image decode
  limit (16384 pixels per side) and, for a CPU frame, a row stride that covers its width and fits
  its pixel buffer; `setRenderTarget` refuses anything else, counts it and keeps the previous
  frame. On Geode a texture frame must belong to the wrapping device, be a texture that device
  allocated (not a registration of another context's export or a surface frame), be RGBA8Unorm
  premultiplied with one sample, allow sampled usage and be at least the frame's dimensions; every
  runtime texture is 2D with one layer and one mip level. A frame that fails these checks still
  binds, paints nothing and increments a counter, and its lease retires as usual. Neither aborts the
  frame.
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
- Rendering tests run on TinySkia and Geode through the `donner_cc_test` variants.
- Stage 2: switch fallback with and without the declared extension, multi-token lists, unknown
  tokens.
- Stage 1 (`//donner/svg/renderer/tests:foreign_object_tests`, `//donner/svg/tests:svg_tests`,
  `//donner/svg/renderer/tests:renderer_driver_tests`): no content rendered, the rectangle as an
  ancestor's and its own bounding box, children kept out of every box, empty sizes, the element's
  own filter and clip path, `<use>` instances, geometry setters, painted bounds and `<switch>`.
- Stage 3 (`//donner/svg/renderer/tests:foreign_object_render_target_tests`,
  `foreign_object_invalidation_tests`, `foreign_object_resource_limit_tests` and
  `foreign_object_compositor_tests`, plus cases in `renderer_driver_tests` and `svg_tests`): pixel
  tests through `CompareBitmapToBitmap` with `PixelmatchIdentityParams` against an independently
  composed expected bitmap (the frame placed at integer device offsets, at 1:1 or an integer scale
  with nearest-neighbor sampling); rebinding, clearing, `<use>`, opacity, clip path, parent mask,
  overflow under a filter and under a transform; a draw recorded before a new binding and replayed
  after it shows the recorded frame; Geode upload accounting keeps one texture per bound frame;
  texture frames paint nothing and are never read back; validation, budget and extreme-geometry
  limits; painted bounds and hit testing; the invalidation and compositor checks described above.
- Stage 4: Geode readback and upload accounting asserts zero for texture frames, including through
  compositor re-rasterization and for every renderer on the device; device-mismatch and
  invalid-frame tests; lifetime tests that the host's texture reference is released only after
  retirement; callback reentrancy (a callback that drops the renderer and its device, and one that
  binds the next frame); and a new host frame per composite adding no queue-idle waits over CPU
  frames and running no callback inside a composite.
- Stage 6: the example runs as a test that decodes the committed clip, checks frame count and size,
  and compares one rendered frame with an expected bitmap composed from the same decoded pixels.

No resvg suite case covers `foreignObject`; Donner suite cases cover the element instead.

## Video Example

`examples/svg_video.cc` loads `examples/video/player.svg`, a decorative frame around a
`foreignObject` gated by the RenderTarget extension in a `<switch>` with a fallback, declares the
extension, and binds decoded video frames to the element, decoding, binding and drawing one frame
at a time. Headless mode writes PNGs of chosen frames and is a test; with `--config=geode`,
`--window` plays the clip in a GLFW window through the host texture path, uploading each decoded
frame into the host's own texture (host work, outside Donner's render path) before lending it.

The decoder is the upstream dav1d 1.5.4 release with its Bazel Central Registry build overlay, imported with `dev_dependency = True`
in the root module and in `examples/MODULE.bazel`. Only the example's AV1 library links it, behind
a small decoder interface, so another codec replaces one file and one target. Its BSD-2-Clause
notice is in the license catalog and embedded in the example. The example reads the IVF container,
a fixed 32-byte header followed by 12-byte frame headers, with bounds-checked parsing, and enforces
limits on dimensions, frame size, frame count, pictures held between calls and total decoded
pixels; the reader and the decoder wrapper each have a fuzz target.

The clip, `examples/video/clip.ivf`, is `examples/video/clip.svg` rendered by Donner at 320 by 180
for 48 frames at 24 frames per second, encoded once to AV1 in IVF by `examples/video/make_clip.sh`,
which records the encoder, its version and its settings. It is 11,374 bytes of Donner-rendered
content, so it carries no third-party media license. No AV1 encoder in the registry is practical
as a dependency, so encoding is that documented offline step; decoding, rendering and testing are
hermetic.

Size and dependency guards: configured dependency audits forbid dav1d in the library, the
command-line tool, the editor binary and the Wasm bundles, so no product and no size budget
reaches it.

Decoders that were compared, against the constraints of an example-only dependency with a
permissive license, hermetic through Bazel with a released version and checksum, and a small
license-clean clip:

| Option         | License      | BCR pin                    | Notes                              |
| -------------- | ------------ | -------------------------- | ---------------------------------- |
| dav1d (AV1)    | BSD-2-Clause | `dav1d` 1.5.4              | C only; no assembler or Perl       |
| pl_mpeg        | MIT          | None: no releases          | Commit pins only                   |
| libwebp (WebP) | BSD-3-Clause | `libwebp` 1.6.0.bcr.2      | Encodes in Bazel; animation format |
| libvpx (VP9)   | BSD-3-Clause | `libvpx` 1.16.0.bcr.beta.3 | Needs NASM and Perl                |
| libaom (AV1)   | BSD-2-Clause | `aom` 3.13.3.bcr.1         | Needs NASM, Perl, Highway, more    |

dav1d is a real video codec with the smallest dependency graph of the options that has a released
version, and the registry entry supplies the archive checksum. Animated WebP through libwebp would
generate the clip inside Bazel but is an animation format rather than a video codec, and pl_mpeg
would need an exception to the release-pin rule.

## Alternatives Considered

- Pull-based content sources, where Donner asks a host callback for the current frame while
  drawing. Rejected: it runs host code under document access and hides invalidation; push binding
  makes every change an explicit document write.
- A document-level registry of named render targets that markup references, for example through an
  attribute. Rejected: it gives documents an identifier namespace to guess and couples markup to
  host setup. Hosts already find elements by id.
- A Donner-owned texture the host renders into. Rejected for the first version: it makes Donner
  allocate host-sized GPU memory and own the producer synchronization. A host that wants this can
  bind the output of a Donner render, which is already a `RendererImage`.
- Rendering XHTML children with a minimal text layout. Out of scope; it would be an HTML engine in
  miniature.

## Decisions

- Fit mode is fill for the first version: the frame always fills the content box. The CSS
  `object-fit` property does not apply to `foreignObject` content in SVG 2.
- Reporting the device size at which each bound element was drawn stays future work.
- Stage 1 follows the SVG 2 CR for `overflow`: no user agent rule, so the initial `visible`
  applies, pending the open question below.
- The frame types live in the leaf header `RendererImage.h`, so the element library can depend on
  them without the text-tier-dependent renderer interface.
- The video example decodes AV1 in IVF with dav1d 1.5.4, an example-only development dependency
  behind the example's decoder interface, and commits a clip rendered by Donner and encoded once
  offline by `examples/video/make_clip.sh` (11,374 bytes); see Video Example.
- A content-frame mark has a single consumer, the first drawing preparation after a binding. A
  per-element content revision that each renderer compares against would remove that contract, but
  it needs every change-tracking renderer, the compositor included, to keep and compare revisions.

## Open Questions

- `overflow` default: follow the SVG 2 CR (`visible`, no user agent rule) or the browsers
  (`overflow: hidden` in their user agent stylesheets)? It has no visible effect until a fit mode
  other than fill exists. Stage 1 follows the CR.
- References into a `foreignObject` subtree (a gradient defined inside it, for example) keep their
  current resolution behavior; browsers differ here, and no stage changes it.

## Future Work

- [ ] Report the device size each bound element was drawn at, so a host can decode or render at
      matching resolution.
- [ ] Optional fit modes for host content.
- [ ] Hit testing that reports the element-local point inside a bound element, so hosts can route
      input to their content.
- [ ] Host texture frames in the browser and Wasm editor, where the application thread owns the
      GPU device and workers carry only commands and resource identities.
