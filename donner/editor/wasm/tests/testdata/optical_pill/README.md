# Optical pill full-fixture baselines

These PNGs pin the visible optical-pill fixture separately for each rendering engine. The browser
test compares each full render to its same-engine baseline at pixel identity, then hides the label
and retains the independent Donner-vs-Chromium shape comparison with zero non-antialiased pixel
mismatches. The shape comparison adds one transparent pixel around both images so pixelmatch can
classify antialiasing at the pill's outer edges.

- `*_donner.png`: Donner's native TinySkia renderer using the embedded `PillSans` face.
- `*_chromium.png`: Playwright Chromium revision 1255 (Chrome for Testing 159.0.8154.6) using the
  same embedded face. The dedicated Playwright config forces software rasterization for repeatable
  edge coverage. Chromium rasterizes the SVG image into a software canvas and uses unhinted
  grayscale glyphs for the captured label.
- `macos_vm/*_chromium.png`: the same Chromium capture on the hosted and self-hosted macOS VM
  lanes. Their five captures are byte-identical. They differ from desktop by one channel step at
  some opaque glyph edges. Each lane must still match its expected pixels exactly.

The browser test explicitly verifies that `PillSans` is loaded before accepting either engine's
output. Regeneration must preserve the per-engine naming and use the canonical pixelmatch
comparator; cross-engine glyph differences are not accepted as same-engine baseline changes.
