# Design: Animated GIF in `<image>`

**Status:** Implemented
**Author:** Not attributed
**Model:** Withheld
**Requested by:** Jeff McGlynn
**Created:** 2026-11-30
**Tracking:** [#2839](https://github.com/jwmcglynn/donner/issues/2839),
[#2899](https://github.com/jwmcglynn/donner/issues/2899); reuses the content-frame invalidation
seam of [0074](0074-foreign_object_host_content.md)

## Summary

`ImageLoader` decodes GIF first frames through `GifAnimation` and `GifFrameDecoder`, leaving
uncovered pixels transparent as browsers do. Animated `<image>` playback builds on that same
decoder and advances on the host-driven document clock that SMIL animation already uses, without a
reparse, a style or layout pass, or a render-tree rebuild when the frame changes, and with
resource limits that cover the whole animation rather than one frame.

User-facing usage and host scheduling are documented in \ref GettingStartedAnimation and
\ref xml_image; editor Preview scheduling is documented in \ref EditorArchAnimationPreview.

## Goals

- Decode every frame of a GIF with its delay, disposal method and the loop count from the Netscape
  application extension, one frame at a time, retaining at most two canvases.
- Select the frame from document time (`SVGDocument::setTime`), so a GIF advances on the same clock
  as SMIL animation. A render at time zero shows the first frame, so static renders are unchanged.
- Report the next frame boundary so an idle host wakes only when a frame changes.
- Mark only the `<image>` with the content-frame mark on a frame change; never reparse, restyle,
  re-lay out or rebuild the render tree for it.
- Bound memory, decode work per pass and work per draw for hostile inputs.

## Non-Goals

- Other animated raster formats (APNG, animated WebP).
- Playing a GIF inside an SVG document loaded through `<image>`: such a sub-document is static, so
  its GIFs show their first frame.
- A clock inside Donner. The host keeps choosing the document time.

## Next Steps

None.

## Implementation Plan

Each stage is safe to merge on its own.

- [x] Stage A: decoding.
  - [x] `GifAnimation` indexes frames, delays, disposal, transparency, interlace and the loop count
        without decoding pixels, admitting frames until a limit is reached.
  - [x] `GifFrameDecoder` composites one frame per call onto a canvas, lazily, with restart.
  - [x] `ImageLoader` decodes GIF first frames through `GifAnimation` and `GifFrameDecoder`,
        keeping uncovered pixels transparent
        ([#2899](https://github.com/jwmcglynn/donner/issues/2899)).
  - [x] Unit tests for every disposal method, transparency, interlace, clipping, limits and
        malformed input; the image loader fuzzer indexes and decodes GIF inputs.
- [x] Stage B: playback.
  - [x] Attach `GifAnimation` to `ImageResource` in `ImageLoader` for GIFs with more than one
        admitted frame and charge both the index and the decoder's retained buffers through the
        non-latching decoded-image reservation.
  - [x] Frame selection from document time (`N + 1` plays for positive loop count `N`, forever for
        `0`, once when absent), with the per-draw work bound below.
  - [x] Mark the `<image>` with the content-frame mark when its frame changes, and report the next
        frame boundary through `components::AnimationSystem::nextAnimationFrameTime(Registry&)`.
  - [x] TinySkia and Geode drawing; Geode replaces the resident texture of the image's revision.
  - [x] Zero-work counters and compositor coverage, as for `foreignObject` frames.
- [x] Stage C: hosts.
  - [x] The editor Preview mode redraws on reported boundaries, and the animation example exercises
        document-clock GIF playback.
  - [x] Spec audit rows and user documentation.

## Architecture

### Decoding

`GifAnimation::Parse` walks the GIF blocks once. It records the logical screen, the global color
table, the Netscape (or `ANIMEXTS1.0`) loop count, and for each frame its rectangle, interlace
flag, disposal method, transparent index, delay and the offsets of its color table and LZW data.
It shares the loaded encoded bytes, without a copy, and decodes no pixels. A graphic control
extension applies to the next image only. Other extensions are skipped, the plain-text extension
included: as in Chromium and Firefox, no text is drawn, and a graphic control extension followed by
a plain-text extension still applies to the image after it.

`GifFrameDecoder` turns that index into pixels:

- Nothing is decoded until `advance()` is called, and each call decodes exactly one frame.
- Going back is `restart()` followed by advancing again; there is no call that decodes to an
  arbitrary frame in one step. A caller can therefore stop after a work budget and continue later.
- `advance()` decodes the frame's LZW data first, then applies the previous frame's disposal, then
  draws. A frame that fails to decode changes nothing and ends the animation at the frame before
  it, across restarts as well.

Compositing follows browsers:

| Disposal                    | Before the next frame                                      |
| --------------------------- | ---------------------------------------------------------- |
| unspecified, do not dispose | The frame stays.                                           |
| restore to background       | The frame's rectangle becomes transparent.                 |
| restore to previous         | The rectangle returns to the canvas from before the frame. |

The canvas starts transparent. A frame's rectangle may extend past the logical screen; it is
clipped, and only its part inside the screen is stored. A frame that does not intersect the screen
at all ends admission, like a zero-size frame. Transparent-index pixels and indices past the color
table are not drawn; they leave the canvas as it was.

Both static `<image>` loading (`ImageLoader`) and animated playback (`GifFrameDecoder`) decode
frame 0 onto a transparent logical-screen canvas. Pixels outside frame 0's rectangle or matching
its transparent index remain `{0, 0, 0, 0}` transparent, ignoring the header's background color
index as Chromium and Firefox do ([#2899](https://github.com/jwmcglynn/donner/issues/2899)). Later
frames likewise never fill from the header's background color.

LZW follows the GIF variant: a minimum code size of 2 to 8, codes from that size plus one up to 12
bits, a 4096-entry table that stops growing when full, and the clear and end-of-information codes.
A missing leading clear code is accepted, as browsers do. A code past the next table entry, a first
code that is not a literal, or a frame whose data ends (with or without the end-of-information
code) before supplying every pixel is malformed, and ends the animation before that frame.
Decoding stops at the frame's last pixel and ignores any data after it, so the LZW work for a
frame is at most twice its pixel count plus one 4096-entry chain, whatever the data holds.

Ending the animation on truncated pixel data is a deliberate choice. The alternative, which
browsers take for a file still downloading, is to show the partial frame with its missing pixels
left as they were. Donner loads a resource whole, so truncated data here means a damaged file, and
a frame that is never complete would otherwise be shown on every loop.

### Timing

A stored delay of 10 ms or less, zero included, is shown for 100 ms, following browsers. A frame
without a graphic control extension has a zero delay and so lasts 100 ms. Loop count follows the
Netscape 2.0 extension as browsers implement it: a positive stored count `N` repeats the animation
`N` times after the initial play (`N + 1` plays total) and holds its last frame, `0` repeats
forever, and a file without the extension plays once and holds its last frame.

### Playback

The image's frame at document time `t` comes from the delays: the elapsed time within the current
loop selects the frame, and after the last loop the last frame is held.

A host can set any time, so a draw bounds its decode work. A draw advances the decoder by at most
64 MiB of canvas bytes (about eight 1920x1080 frames); if the frame for `t` is behind the decoder,
it restarts first, and the restart counts against the same budget. When the budget runs out before
the frame for `t` is reached, the draw shows the newest frame reached and reports an immediate next
boundary, so the host draws again until the image has caught up. A forward step of one frame, the
ordinary case, costs one frame.

On a frame change `SVGDocument::setTime()` marks only the `<image>` with the content-frame mark of
[0074](0074-foreign_object_host_content.md) without decoding pixels: nothing but its pixels
changed, and every consumer that draws it (`<use>` copies, patterns, masks, markers, `feImage`) is
reached by that mark's spread. `RendererUtils::prepareDocumentForRendering()` decodes up to the
per-draw budget and updates `LoadedImageComponent` via `registry.patch`, invalidating TinySkia's
cached premultiplied pixels and replacing Geode's resident GPU texture for the new revision.
`components::AnimationSystem::nextAnimationFrameTime(Registry&)` returns the earliest next frame
or declarative animation boundary (current document time when a continuous declarative animation is
active or a GIF is still catching up, and `std::nullopt` when static, finished, or in
`ProcessingMode::SecureStatic`). The
decoder's retained buffers are charged to the document's decoded-image budget before it is created,
through the non-latching decoded-image reservation.

## Security / Privacy

GIF bytes come from the document and are untrusted. Limits for the whole animation:

- Logical screen: 16384 pixels per side, the same cap as other images.
- Frames: 4096.
- Duration: 600 seconds after the delay clamp.
- Work per pass: canvas bytes summed over the admitted frames, at most 4096 per encoded input byte,
  at least 1 MiB and at most 4 GiB.
- LZW work per frame: at most twice the frame's pixels plus one chain. A frame's pixels are bounded
  by its data as well: with 12-bit codes and chains of at most 4096 entries, one input byte yields
  at most about 2731 pixels.

Frames are admitted in file order until one of these is reached or a block is malformed
(truncated, zero-size, outside the screen, or without any color table); the animation ends at the
last admitted frame. An animation whose first frame is not admitted is no animation, and the image
behaves as it does today. The work bound is a CPU bound per pass, not a memory bound: each frame is
charged the full canvas it produces, so a pass, including the replay after a restart, decodes at
most that budget.

Memory retained, with every size computed in 64 bits and checked before narrowing to `size_t`:

- `ImageResource` pixels: width x height x 4 of the first frame. Charged at load through the
  decoded-image admission, as today.
- `GifAnimation`: the encoded file, shared with the caller and never copied, plus one fixed-size
  entry per frame (48 bytes on 64-bit platforms, at most 4096 entries). `ImageLoader` attaches an
  animation to `ImageResource` only for a GIF with more than one admitted frame and charges its
  held bytes through the non-latching decoded-image reservation; if refused, the image loads
  without its animation and only the pixels are charged. A single-frame GIF keeps no animation and
  holds nothing beyond its pixels.
- `GifFrameDecoder`: the RGBA canvas (screen width x height x 4), a second canvas only when a
  frame restores to previous, and the color indices of the largest frame's part inside the screen,
  at most one byte per screen pixel. Charged by `GifFrameDecoder::Create` before anything is
  allocated.
- LZW tables: about 20 KiB, fixed, on the stack while one frame decodes. Not charged.

While indexing, the frame list grows to at most 4096 entries and is released if indexing fails or
the caller refuses admission.

Each stage A invariant has a CI target that enforces it. All but the last are cases of
`//donner/svg/resources:gif_animation_tests`:

- Storage follows the visible part of a frame, so an oversize descriptor allocates only that part:
  `OversizeFrameDescriptorsAllocateOnlyTheVisiblePart`,
  `OversizeFramesPartlyOutsideTheScreenAreClipped`, `FramesPastTheScreenAreClipped`.
- Retained sizes narrow only when they fit: `RetainedBytesNarrowOnlyWhenTheyFit`.
- Decoder buffers are charged before allocation: `RetainedBytesAreChargedBeforeAllocation`.
- Indexing shares the encoded bytes without copying them, and static first-frame decoding matches
  frame 0 with transparent uncovered pixels: `ParseSharesTheEncodedBytes`,
  `UncoveredFirstFramePixelsRemainTransparent`, `FirstFrameMatchesImageLoader`,
  `//donner/svg/resources:image_loader_tests` (`GifUncoveredFirstFramePixelsAreTransparent`), and
  `//donner/svg/renderer/tests:renderer_regression_tests`
  (`GifImageUncoveredFirstFramePixelsRemainTransparent`).
- LZW work is the frame's pixels plus one chain: `LzwStopsAtTheLastPixel`,
  `LzwWorkIsPixelsPlusOneChain`.
- Frame, duration, work-per-pass and dimension limits: `EachLimitEndsAdmission`,
  `AbsurdDeclaredCountsAreBounded`.
- Malformed blocks and LZW streams end admission or the animation: the `GifAnimationMalformedTest`
  cases.
- On arbitrary input, the retained bytes stay within two canvases plus one index per screen pixel,
  and the canvas size, frame count and work per pass hold for every frame:
  `//donner/svg/resources:image_loader_fuzzer` (corpus replay, including an oversize-frame seed)
  and its `image_loader_fuzzer_soak` run.

Each stage B invariant also has a CI target that enforces it:

- Multi-frame attachment, single-frame fallback and non-latching `heldBytes()` admission:
  `//donner/svg/resources:image_loader_tests` and
  `//donner/svg/components/resources/tests:gif_playback_tests`.
- Exact millisecond boundary rounding, loop-count semantics, truncated-frame stopping, per-draw
  64 MiB catch-up budget and non-latching `retainedBytes()` reservation / release:
  `//donner/svg/components/resources/tests:gif_playback_tests`.
- `components::AnimationSystem::nextAnimationFrameTime(Registry&)` scheduling and
  `ProcessingMode::SecureStatic` / sub-document frame-0 enforcement: `//donner/svg/tests:svg_tests`
  and `//donner/svg/renderer/tests:gif_invalidation_tests`.
- Zero reparse, style, layout and rebuild work on GIF frame changes, hit-test preservation, and
  single-upload zero-readback Geode texture replacement:
  `//donner/svg/renderer/tests:gif_invalidation_tests` (TinySkia and Geode).
- Compositor parity and non-re-rasterization of unrelated segments and promoted layers across
  direct `<image>`, `<use>`, `<pattern>`, `<mask>`, `<marker>` and `<feImage>` references:
  `//donner/svg/renderer/tests:gif_compositor_tests` (TinySkia and Geode).
- Non-blocking editor schedule queries, boundary-driven Preview wakes and redraws (staying idle on
  static or finished documents), and documented example GIF playback:
  `//donner/editor/tests:async_svg_document_tests`, `//donner/editor/tests:editor_shell_tests`,
  `//examples:svg_animation_test`, and `//tools:documented_examples_tests`.

## Testing and Validation

- Stage A: unit tests of indexing, delays and the clamp, loop counts, lazy one-frame-per-call
  decoding and restart, each disposal method, transparency, interlace, local color tables,
  clipping (oversize and partly outside frames included), each limit (with small values injected
  through the limits), retained-byte admission and its 64-bit arithmetic, shared-byte indexing,
  LZW work, indices past the color table, plain-text extensions, truncated blocks, zero-size
  frames, missing color tables, the LZW rules above and bad minimum code sizes. Frame 0 is compared
  with `ImageLoader` and independent expected bitmaps, and frames from Donner's own GIF encoder
  round-trip exactly. The image loader fuzzer indexes and decodes GIF inputs, with authored
  multi-frame seeds.
- Stage B: pixel tests at chosen document times on both backends through the canonical bitmap
  compare; zero reparse, style, layout and rebuild counts across frame changes; compositor tests
  that unrelated layers are not re-rasterized.

## Decisions

- The decoder is in Donner: the single-image decoder offers no public frame-at-a-time path, and
  decoding all frames at once defeats the decoded-image budget.
- Delays of 10 ms or less become 100 ms.
- Past a limit, playback stops on the last admitted frame.
- Truncated pixel data ends the animation before that frame rather than showing it partly drawn.
- Logical-screen pixels left uncovered by frame 0 remain transparent in both static and animated
  GIF decoding, ignoring the header's background color index as browsers do
  ([#2899](https://github.com/jwmcglynn/donner/issues/2899)).
- A positive Netscape loop count `N` plays the animation `N + 1` times (`N` repetitions after the
  initial play) and holds the last frame; `0` repeats forever; an absent extension plays once.
- A GIF inside an SVG document loaded through `<image>` shows its first frame.

## Open Questions

None.
