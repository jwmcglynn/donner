---
name: donner-editor
description: Author, inspect, animate, rig, and verify native SVG2/CSS3 artwork headlessly through the Donner Editor MCP server (`document`, `inspect`, `mutate`, `animate`, `render`).
---

# Donner Editor Agent Workflow

Donner treats SVG2 + CSS3 as the live document—not an export format. Every tool drives the real Donner engine headlessly: named `<g>` groups, stable `id`s, live CSS cascade, Pathfinder booleans, SMIL keyframes, and portable skeletal IK rigs. The file you edit is the file a human opens.

## Launching the MCP Server

Build and run the native binary directly over stdio (supports both MCP newline-delimited JSON and `Content-Length` framing):

```bash
bazel build -c opt //tools/mcp-servers/editor-control:editor_control_mcp_server
bazel-bin/tools/mcp-servers/editor-control/editor_control_mcp_server --profile=agent
```

- `--profile=agent` (default): exposes 5 compact tools (`document`, `inspect`, `mutate`, `animate`, `render`).
- `--profile=full`: also exposes granular QA and `.rnr` replay tools.

## Five-Tool Contract

1. **`document`** (`load_file | load_svg | save | get_source | patch_source | undo | redo`)
   - Always pass `expected_source_revision` on `patch_source` and `mutate` so concurrent edits fail closed.
2. **`inspect`** (`summary | selector | pick | cleanliness`)
   - Use `selector` to query elements by CSS selector and read world bounds/attributes.
   - Use `pick` (`x`, `y`) to inspect the paint-order hit stack at any document coordinate.
   - Use `cleanliness` before finishing to verify `clean: true` (`embedded_raster_count == 0`, named groups, compact path structure).
3. **`mutate`** (atomic revision-guarded batch, single Undo step)
   - `ops`: `select`, `set_attrs`, `set_styles`, `insert`, `delete`, `transform`, `group`, `ungroup`, `reorder`, `pathfinder`.
   - Pathfinder `kind`: `union`, `intersect`, `subtract_front`, `subtract_back`, `exclude`, `unbundle`.
   - Security boundary: `<script>`, `on*` event attributes, and external `http(s)://` hrefs are rejected.
4. **`animate`** (`inspect | seek | set_keyframe | rig_bone | bind_artwork | pose_ik`)
   - `rig_bone`: wraps artwork in a portable plain-SVG pivot `<g>` pair with `data-donner-bone-end` and a `<animateTransform type="rotate" additive="sum">` track so the file renders identically in any SVG viewer.
   - `pose_ik`: solves 2-bone analytic IK or N-bone FABRIK to `(target_x, target_y)` and commits atomic rotation keyframes at `frame` (`0..48` at 24 fps).
   - `set_keyframe`: authors `position`, `rotation`, or discrete `<use>` `drawing` tracks with named presets (`hold`, `linear`, `smooth`, `ease_in`, `ease_out`) or `[x1, y1, x2, y2]` cubic-Bezier curves.
5. **`render`**
   - Single frame (`time_seconds`) or multi-timestamp animation strip (`times_seconds`, up to 64 frames).
   - Reference-guided refinement: pass `reference_png_path` to run `pixelmatch` and receive `differing_pixels`, `diff_pixel_percent`, and `worst_tiles` with the intersecting SVG element selectors (`contributors`) for each tile.

## Recommended Loop

1. Load or create an SVG with semantic `<g id="...">` groups and a `<style>` block (`document`).
2. Construct geometry with primitives and `mutate` Pathfinder booleans—never embed base64 rasters (`<image href="data:image/...">`).
3. If refining against a reference image, call `render` with `reference_png_path`, inspect `worst_tiles[0].contributors`, and patch only those selectors until `diff_pixel_percent < 1.0`.
4. For animation, call `animate` (`rig_bone` -> `pose_ik` / `set_keyframe`), then verify motion with `render` (`times_seconds: [0.0, 0.5, 1.0, 2.0]`).
5. Run `inspect` (`op: "cleanliness"`) and `document` (`op: "save"`).
