# Design: Animated GIF in `<image>`

**Status:** Draft. Stage A (decoding) is in review; stages B and C follow it.
**Author:** Not attributed
**Model:** Withheld
**Requested by:** Jeff McGlynn
**Created:** 2026-11-30
**Tracking:** [#2839](https://github.com/jwmcglynn/donner/issues/2839); reuses the content-frame
invalidation seam of [0074](0074-foreign_object_host_content.md)

## Summary

An `<image>` that references an animated GIF shows only its first frame: the image loader decodes
GIFs with the single-image decoder. This design plays the animation on the host-driven document
clock that SMIL animation already uses, without a reparse, a style or layout pass, or a render-tree
rebuild when the frame changes, and with resource limits that cover the whole animation rather
than one frame.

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

- Land stage A (decoding).
- Implement stage B on top of the content-frame mark once
  [0074](0074-foreign_object_host_content.md) stage 3 is on `main`.

## Implementation Plan

Each stage is safe to merge on its own.

- [ ] Stage A: decoding.
  - [x] `GifAnimation` indexes frames, delays, disposal, transparency, interlace and the loop count
        without decoding pixels, admitting frames until a limit is reached.
  - [x] `GifFrameDecoder` composites one frame per call onto a canvas, lazily, with restart.
  - [x] The image loader attaches the index of a GIF with more than one frame to its
        `ImageResource`; the decoded pixels stay the single-image decode of the first frame.
  - [x] Unit tests for every disposal method, transparency, interlace, clipping, limits and
        malformed input; the image loader fuzzer decodes every frame of multi-frame inputs.
- [ ] Stage B: playback.
  - [ ] Frame selection from document time, with the per-draw work bound below.
  - [ ] Charge the decoder's retained buffers through the decoded-image reservation, and mark the
        `<image>` with the content-frame mark when its frame changes.
  - [ ] Report the next frame boundary through the animation scheduling hosts already use.
  - [ ] TinySkia and Geode drawing; Geode replaces the resident texture of the image's revision.
  - [ ] Zero-work counters and compositor coverage, as for `foreignObject` frames.
- [ ] Stage C: hosts.
  - [ ] The editor and the animation example redraw on the reported boundaries.
  - [ ] Spec audit rows and user documentation.

## Proposed Architecture

### Decoding

`GifAnimation::Parse` walks the GIF blocks once. It records the logical screen, the global color
table, the Netscape (or `ANIMEXTS1.0`) loop count, and for each frame its rectangle, interlace
flag, disposal method, transparent index, delay and the offsets of its color table and LZW data.
It keeps the encoded bytes and decodes no pixels. A graphic control extension applies to the next
image only.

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
clipped, and a frame wholly outside draws nothing. Transparent-index pixels and indices past the
color table are not drawn.

Frame 0 must match what `<image>` shows today, which is the single-image decode. That decoder
fills pixels the first frame does not cover with the global color table entry of the background
index, in its stored blue, green, red order, opaque, when that index is nonzero; frame 0 does the
same, so a host switching from the static image to the animation sees no change. Later frames do
not use the background color.

LZW follows the GIF variant: a minimum code size of 2 to 8, codes from that size plus one up to 12
bits, a 4096-entry table that stops growing when full, and the clear and end-of-information codes.
A missing leading clear code is accepted, as browsers do. A code past the next table entry, a first
code that is not a literal, or a frame whose data ends (with or without the end-of-information
code) before supplying every pixel is malformed, and ends the animation before that frame.

### Timing

A stored delay of 10 ms or less, zero included, is shown for 100 ms, following browsers. A frame
without a graphic control extension has a zero delay and so lasts 100 ms. The loop count is kept as
stored: 0 means forever, and a file without the extension plays once and holds its last frame.

### Playback (stage B)

The image's frame at document time `t` comes from the delays: the elapsed time within the current
loop selects the frame, and after the last loop the last frame is held.

A host can set any time, so a draw bounds its decode work. A draw advances the decoder by at most
64 MiB of canvas bytes (about eight 1920x1080 frames); if the frame for `t` is behind the decoder,
it restarts first, and the restart counts against the same budget. When the budget runs out before
the frame for `t` is reached, the draw shows the newest frame reached and reports an immediate next
boundary, so the host draws again until the image has caught up. A forward step of one frame, the
ordinary case, costs one frame.

On a frame change the `<image>` receives the content-frame mark of
[0074](0074-foreign_object_host_content.md): nothing but its pixels changed, and every consumer
that draws it (`<use>` copies, patterns, masks, markers, `feImage`) is reached by that mark's
spread. The decoder's retained buffers are charged to the document's decoded-image budget before
it is created. Today that goes through the image loader's admission callback, which can latch the
shared budget on refusal; moving it to the non-latching reservation is part of stage B.

## Security / Privacy

GIF bytes come from the document and are untrusted. Limits for the whole animation:

- Logical screen: 16384 pixels per side, the same cap as other images.
- Frames: 4096.
- Duration: 600 seconds after the delay clamp.
- Work per pass: canvas bytes summed over the admitted frames, at most 4096 per encoded input byte,
  at least 1 MiB and at most 4 GiB.
- Memory: one canvas, a second one only when a frame restores to previous, and the color indices of
  the largest frame.

Frames are admitted in file order until one of these is reached or a block is malformed
(truncated, zero-size, or without any color table); the animation ends at the last admitted frame.
An animation whose first frame is not admitted is no animation, and the image behaves as it does
today. The work bound is a CPU bound per pass, not a memory bound: each frame is charged the full
canvas it produces, so a pass, including the replay after a restart, decodes at most that budget.
Memory is bounded separately by the two canvases.

## Testing and Validation

- Stage A: unit tests of indexing, delays and the clamp, loop counts, lazy one-frame-per-call
  decoding and restart, each disposal method, transparency, interlace, local color tables,
  clipping, each limit (with small values injected through the limits), retained-byte admission,
  truncated blocks, zero-size frames, missing color tables, the LZW rules above and bad minimum
  code sizes. Frame 0 is compared with the single-image decode, and frames from Donner's own GIF
  encoder round-trip exactly. The image loader fuzzer decodes every frame of multi-frame inputs,
  with authored multi-frame seeds.
- Stage B: pixel tests at chosen document times on both backends through the canonical bitmap
  compare; zero reparse, style, layout and rebuild counts across frame changes; compositor tests
  that unrelated layers are not re-rasterized.

## Decisions

- The decoder is in Donner: the single-image decoder offers no public frame-at-a-time path, and
  decoding all frames at once defeats the decoded-image budget.
- Delays of 10 ms or less become 100 ms.
- Past a limit, playback stops on the last admitted frame.
- A GIF inside an SVG document loaded through `<image>` shows its first frame.

## Open Questions

- Whether a stored loop count of N plays the animation N times or N plus one times; stage B decides
  and tests it.
