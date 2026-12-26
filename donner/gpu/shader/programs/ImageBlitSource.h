#pragma once
/// @file
/// Authoritative WGSL for textured quads, masks and CSS blend modes.
#include "donner/gpu/shader/wgsl/Compiler.h"
namespace donner::gpu::shader::programs {
/// Authoritative WGSL for textured quads, masks and CSS blend modes.
inline constexpr wgsl::SourceText kImageBlitSource{
    R"wgsl(// Geode image blit pipeline: renders a textured quad.
//
// Shared by:
//   - `drawImage`: SVG <image> elements (via GeoEncoder::drawImage).
//   - patterns: pattern tile sampled as repeating fill.
//
// Unlike the Slug fill pipeline, this shader does *no* coverage computation -
// it's a straightforward 2-triangle textured quad. The vertex shader maps
// unit-square corners into target-pixel space using the host-supplied
// destination rectangle and MVP, then the fragment shader samples the
// texture and multiplies by the opacity uniform.
//
// The pipeline blend state is premultiplied-source-over (same as Slug fill),
// so the fragment shader premultiplies RGB by (alpha * opacity) before
// writing. ImageResource uploads are premultiplied before filtering; callers
// identify any remaining straight-alpha textures through the uniform.

struct Uniforms {
  // Model-view-projection matrix - maps target-pixel space to clip space.
  // Built by the host exactly like the Slug fill pipeline's MVP.
  mvp: mat4x4f,
  // Destination rectangle in target-pixel space (x0, y0, x1, y1).
  // Quad corners come from (unit.x ? x1 : x0, unit.y ? y1 : y0).
  destRect: vec4f,
  // Source UV rectangle (u0, v0, u1, v1), in normalized [0,1] texture space.
  // For a full-image blit this is (0,0,1,1). For pattern tile sampling
  // the caller may pass a sub-rect.
  srcRect: vec4f,
  // Target dimensions in pixels. Used to map fragment positions to the
  // path-clip mask texture's normalized UVs.
  targetSize: vec2f,
  // Overall multiplier applied to the sampled texel for layer and pattern composites.
  // Direct image draws use 1; the element's opacity belongs to its isolated layer.
  opacity: f32,
  // 0 = texture stores STRAIGHT alpha. The fragment shader will premultiply
  // by `alpha * opacity` before writing.
  // 1 = texture already stores PREMULTIPLIED alpha. This includes
  // `drawImage` uploads, whose `ImageResource` pixels are premultiplied before
  // upload, and `blitFullTarget` layer/pattern compositing from premultiplied
  // offscreen targets. The shader multiplies the entire texel by `opacity` and
  // writes the result as-is.
  sourceIsPremult: u32,
  // Mask coverage selector for the texture bound at binding 3:
  // 0 disables masking, 1 uses sRGB luminance, 2 alpha, and 3 linearRGB luminance.
  // When 0, the mask texture binding carries the 1x1 dummy and the
  // shader skips the sampling entirely.
  maskMode: u32,
  // When `maskMode != 0`, pixels outside `maskBounds` (x0, y0, x1, y1)
  // in target-pixel space are discarded. When zero, the field is
  // unused. Used to honour the `<mask>` element's x/y/width/height
  // attributes.
  applyMaskBounds: u32,
  // Mask bounds rectangle (x0, y0, x1, y1) in target-pixel space -
  // only read when `applyMaskBounds != 0`. Sits at offset 128 so it
  // remains 16-byte (`vec4f`) aligned without explicit padding.
  maskBounds: vec4f,
  // SVG `mix-blend-mode` selector. `0` = plain source-over
  // (or `maskMode` when set). `1..=16` map to the enumeration in
  // `donner::svg::MixBlendMode` in the same order. When non-zero, the
  // fragment shader samples the `dstSnapshotTexture` at binding 4 and
  // composites the content through the matching W3C Compositing
  // formula before writing. `maskMode` and `blendMode` are mutually
  // exclusive; the host sets at most one per draw.
  blendMode: u32,
  // Nonzero when a path-clip mask is bound at binding 5 and
  // should gate the SOURCE content before mask/blend compositing.
  hasClipMask: u32,
  // 0 = linear, 1 = nearest texel, 2 = CSS pixelated two-stage sampling,
  // 3 = Mitchell-Netravali cubic (B = C = 1/3) over the source rectangle,
  // 4 = bilinear through the anchored texel mapping below.
  samplingMode: u32,
  // Nonzero when an edge of the rectangular clip lies between pixels; `clipRect`
  // then holds its exact edges. The scissor applies a clip on whole pixels.
  hasFractionalClip: u32,
  // Device pixels per source texel after the complete image transform.
  pixelatedScale: vec2f,
  // Anchored bilinear sampling: whole texel coordinate of the anchor pixel.
  texelWholeX: i32,
  texelWholeY: i32,
  // Bilinear, nearest, and cubic sampling map target pixel position p to source texel coordinates:
  // x = p.x * texelFromTargetX.x + (p.y * texelFromTargetX.y + texelFromTargetX.z), likewise y.
  // Anchored bilinear sampling maps it relative to the anchor pixel a = (anchorX, anchorY), with
  // q = p - a: x = q.x * texelFromTargetX.x + (q.y * texelFromTargetX.y + texelFromTargetX.z) +
  // texelWholeX, where the z terms are the anchor's fractional texel coordinate.
  texelFromTargetX: vec4f,
  texelFromTargetY: vec4f,
  // Anchored sampling: the anchor pixel.
  anchorX: i32,
  anchorY: i32,
  hasClipPolygon: u32,
  dilateQuad: u32,
  clipRect: vec4f,
  clipPolygonPlanes: array<vec4f, 4>,
};

@group(0) @binding(0) var<uniform> uniforms: Uniforms;
@group(0) @binding(1) var imageSampler: sampler;
@group(0) @binding(2) var imageTexture: texture_2d<f32>;
// Mask input - bound to a 1x1 dummy when
// `maskMode == 0`. Sampled with the same `imageSampler` so texels are
// interpolated between source pixels consistently with the content.
@group(0) @binding(3) var maskTexture: texture_2d<f32>;
// Destination snapshot for `mix-blend-mode`. Bound to a
// 1x1 dummy when `blendMode == 0`. When non-zero, this is a copy of
// the parent render target captured before the blend blit pass, so
// the blend formula can read the backdrop without the feedback loop
// of sampling the pass's own color attachment.
@group(0) @binding(4) var dstSnapshotTexture: texture_2d<f32>;
// Path-clip mask input. Bound to a 1x1 dummy when
// `hasClipMask == 0`. Sampled in target-pixel space rather than source
// UV space so it applies equally to whole-target blits and partial image draws.
@group(0) @binding(5) var clipMaskTexture: texture_2d<f32>;

fn clip_mask_coverage(pixel_center: vec2f) -> f32 {
  let dims = vec2i(textureDimensions(clipMaskTexture));
  let texel = clamp(vec2i(round(pixel_center - vec2f(0.5))), vec2i(0), dims - vec2i(1));
  let sample = textureLoad(clipMaskTexture, texel, 0);
  return clamp((sample.r + sample.g + sample.b + sample.a) * 0.25, 0.0, 1.0);
}

// Area of the pixel inside a rectangular clip whose edges lie between pixels.
fn fractional_clip_coverage(pixel_center: vec2f) -> f32 {
  let low = max(pixel_center - vec2f(0.5), uniforms.clipRect.xy);
  let high = min(pixel_center + vec2f(0.5), uniforms.clipRect.zw);
  let size = max(high - low, vec2f(0.0));
  return size.x * size.y;
}

// Area of the pixel (or its fractional-clip sub-rect) inside the convex clip polygon.
fn polygon_clip_coverage(pixel_center: vec2f) -> f32 {
  var box_lo = vec2f(-0.5, -0.5);
  var box_hi = vec2f(0.5, 0.5);
  if (uniforms.hasFractionalClip != 0u) {
    let low = max(pixel_center - vec2f(0.5), uniforms.clipRect.xy);
    let high = min(pixel_center + vec2f(0.5), uniforms.clipRect.zw);
    if (high.x <= low.x || high.y <= low.y) {
      return 0.0;
    }
    box_lo = low - pixel_center;
    box_hi = high - pixel_center;
  }

  let center = (box_lo + box_hi) * 0.5;
  let half = (box_hi - box_lo) * 0.5;
  var all_inside = true;
  for (var i = 0u; i < 4u; i = i + 1u) {
    let plane = uniforms.clipPolygonPlanes[i];
    let d_center = plane.x * (pixel_center.x + center.x) +
                   plane.y * (pixel_center.y + center.y) + plane.z;
    let radius = abs(plane.x) * half.x + abs(plane.y) * half.y;
    if (d_center <= -radius) {
      return 0.0;
    }
    if (d_center < radius) {
      all_inside = false;
    }
  }
  if (all_inside) {
    return (box_hi.x - box_lo.x) * (box_hi.y - box_lo.y);
  }

  var verts: array<vec2f, 8>;
  verts[0] = vec2f(box_lo.x, box_lo.y);
  verts[1] = vec2f(box_hi.x, box_lo.y);
  verts[2] = vec2f(box_hi.x, box_hi.y);
  verts[3] = vec2f(box_lo.x, box_hi.y);
  var count: u32 = 4u;

  for (var i = 0u; i < 4u; i = i + 1u) {
    let plane = uniforms.clipPolygonPlanes[i];
    let d_origin = plane.x * pixel_center.x + plane.y * pixel_center.y + plane.z;
    var out_verts: array<vec2f, 8>;
    var out_count: u32 = 0u;
    var prev = verts[count - 1u];
    var prev_d = plane.x * prev.x + plane.y * prev.y + d_origin;
    for (var j = 0u; j < count; j = j + 1u) {
      let curr = verts[j];
      let curr_d = plane.x * curr.x + plane.y * curr.y + d_origin;
      let prev_in = prev_d >= 0.0;
      let curr_in = curr_d >= 0.0;
      if (prev_in != curr_in) {
        let denom = prev_d - curr_d;
        let t = select(0.0, prev_d / denom, abs(denom) > 1e-12);
        if (out_count < 8u) {
          out_verts[out_count] = mix(prev, curr, clamp(t, 0.0, 1.0));
          out_count = out_count + 1u;
        }
      }
      if (curr_in) {
        if (out_count < 8u) {
          out_verts[out_count] = curr;
          out_count = out_count + 1u;
        }
      }
      prev = curr;
      prev_d = curr_d;
    }
    if (out_count < 3u) {
      return 0.0;
    }
    verts = out_verts;
    count = out_count;
  }

  var twice_area: f32 = 0.0;
  for (var j = 0u; j < count; j = j + 1u) {
    let a = verts[j];
    let b = verts[(j + 1u) % count];
    twice_area = twice_area + (a.x * b.y - b.x * a.y);
  }
  return abs(twice_area) * 0.5;
}

fn pixelated_texel(intermediate_coord: vec2i, source_origin: vec2i, source_size: vec2i,
                   multiple: vec2i) -> vec4f {
  let intermediate_size = source_size * multiple;
  let bounded = clamp(intermediate_coord, vec2i(0), intermediate_size - vec2i(1));
  return textureLoad(imageTexture, source_origin + bounded / multiple, 0);
}

fn sample_pixelated(uv: vec2f) -> vec4f {
  let texture_size = vec2i(textureDimensions(imageTexture));
  let source_min = uniforms.srcRect.xy * vec2f(texture_size);
  let source_max = uniforms.srcRect.zw * vec2f(texture_size);
  let source_origin = clamp(vec2i(floor(source_min + vec2f(0.5))), vec2i(0),
                            texture_size - vec2i(1));
  let source_size = max(vec2i(floor(source_max - source_min + vec2f(0.5))), vec2i(1));
  let multiple = vec2i(clamp(floor(uniforms.pixelatedScale + vec2f(0.5)), vec2f(1.0),
                             vec2f(65536.0)));
  let source_uv_size = max(uniforms.srcRect.zw - uniforms.srcRect.xy, vec2f(1e-12));
  let local_uv = clamp((uv - uniforms.srcRect.xy) / source_uv_size, vec2f(0.0), vec2f(1.0));
  let intermediate_size = source_size * multiple;
  let position = local_uv * vec2f(intermediate_size) - vec2f(0.5);
  let base = vec2i(floor(position));
  let fraction = fract(position);

  let top = mix(pixelated_texel(base, source_origin, source_size, multiple),
                pixelated_texel(base + vec2i(1, 0), source_origin, source_size, multiple),
                fraction.x);
  let bottom = mix(pixelated_texel(base + vec2i(0, 1), source_origin, source_size, multiple),
                   pixelated_texel(base + vec2i(1, 1), source_origin, source_size, multiple),
                   fraction.x);
  return mix(top, bottom, fraction.y);
}

// Bilinear sampling evaluated in single-precision float using tiny-skia's inverse texel mapping
// and 4-tap weight accumulation, avoiding hardware bilinear sampler subtexel quantization.
fn sample_bilinear(pixel_center: vec2f) -> vec4f {
  let texture_size = vec2i(textureDimensions(imageTexture));
  let last = texture_size - vec2i(1);
  let row_x = uniforms.texelFromTargetX;
  let row_y = uniforms.texelFromTargetY;
  let coord = vec2f(pixel_center.x * row_x.x + (pixel_center.y * row_x.y + row_x.z),
                    pixel_center.x * row_y.x + (pixel_center.y * row_y.y + row_y.z));
  let fx = (coord.x + 0.5) - floor(coord.x + 0.5);
  let fy = (coord.y + 0.5) - floor(coord.y + 0.5);
  let wx0 = 1.0 - fx;
  let wx1 = fx;
  let wy0 = 1.0 - fy;
  let wy1 = fy;
  let x0 = i32(floor(coord.x - 0.5));
  let y0 = i32(floor(coord.y - 0.5));
  let x1 = i32(floor(coord.x + 0.5));
  let y1 = i32(floor(coord.y + 0.5));
  var result = vec4f(0.0);
  result = result + textureLoad(imageTexture, clamp(vec2i(x0, y0), vec2i(0), last), 0) * (wx0 * wy0);
  result = result + textureLoad(imageTexture, clamp(vec2i(x1, y0), vec2i(0), last), 0) * (wx1 * wy0);
  result = result + textureLoad(imageTexture, clamp(vec2i(x0, y1), vec2i(0), last), 0) * (wx0 * wy1);
  result = result + textureLoad(imageTexture, clamp(vec2i(x1, y1), vec2i(0), last), 0) * (wx1 * wy1);
  return result;
}

// The texel of the source rectangle containing the pixel center under the inverse image
// transform, evaluated in the order tiny-skia's gather uses. Where a texel boundary passes
// through a pixel center, an interpolated texture coordinate can land on either side of it.
fn sample_nearest(pixel_center: vec2f) -> vec4f {
  let texture_size = vec2i(textureDimensions(imageTexture));
  let source_min = uniforms.srcRect.xy * vec2f(texture_size);
  let source_max = uniforms.srcRect.zw * vec2f(texture_size);
  let source_origin = clamp(vec2i(floor(source_min + vec2f(0.5))), vec2i(0),
                            texture_size - vec2i(1));
  let source_size = max(vec2i(floor(source_max - source_min + vec2f(0.5))), vec2i(1));
  let row_x = uniforms.texelFromTargetX;
  let row_y = uniforms.texelFromTargetY;
  let coord = vec2f(pixel_center.x * row_x.x + (pixel_center.y * row_x.y + row_x.z),
                    pixel_center.x * row_y.x + (pixel_center.y * row_y.y + row_y.z));
  let texel = clamp(vec2i(floor(coord)), source_origin,
                    min(source_origin + source_size, texture_size) - vec2i(1));
  return textureLoad(imageTexture, texel, 0);
}

fn anchored_texel(coord: vec2i, source_min: vec2i, source_max: vec2i) -> vec4f {
  return textureLoad(imageTexture, clamp(coord, source_min, source_max), 0);
}

// Bilinear sampling whose weights depend only on the pixel's position relative to the anchor and
// on the anchor's fractional texel coordinate, both exact in single precision. Two draws that
// differ by a whole-pixel move of the target or the source then blend corresponding pixels with
// the same weights; an interpolated texture coordinate, or hardware filtering with its limited
// subtexel precision, does not guarantee that. Edges clamp to the source rectangle.
fn sample_anchored(pixel_center: vec2f) -> vec4f {
  let texture_size = vec2i(textureDimensions(imageTexture));
  let source_min = uniforms.srcRect.xy * vec2f(texture_size);
  let source_max = uniforms.srcRect.zw * vec2f(texture_size);
  let source_origin = clamp(vec2i(floor(source_min + vec2f(0.5))), vec2i(0),
                            texture_size - vec2i(1));
  let source_size = max(vec2i(floor(source_max - source_min + vec2f(0.5))), vec2i(1));
  let last = min(source_origin + source_size, texture_size) - vec2i(1);
  let row_x = uniforms.texelFromTargetX;
  let row_y = uniforms.texelFromTargetY;
  // Offsets from the anchor pixel are computed in integers, so they stay exact for any anchor.
  let q = vec2f(vec2i(floor(pixel_center)) - vec2i(uniforms.anchorX, uniforms.anchorY)) +
          vec2f(0.5);
  let coord = vec2f(q.x * row_x.x + (q.y * row_x.y + row_x.z),
                    q.x * row_y.x + (q.y * row_y.y + row_y.z)) - vec2f(0.5);
  let cell = floor(coord);
  let fraction = coord - cell;
  let base = vec2i(cell) + vec2i(uniforms.texelWholeX, uniforms.texelWholeY);
  let top = mix(anchored_texel(base, source_origin, last),
                anchored_texel(base + vec2i(1, 0), source_origin, last), fraction.x);
  let bottom = mix(anchored_texel(base + vec2i(0, 1), source_origin, last),
                   anchored_texel(base + vec2i(1, 1), source_origin, last), fraction.x);
  return mix(top, bottom, fraction.y);
}

// Mitchell weights in tiny-skia's form, for texels 0.5 and 1.5 texels from the sample.
fn cubic_near(t: f32) -> f32 {
  return ((-21.0 / 18.0 * t + 27.0 / 18.0) * t + 9.0 / 18.0) * t + 1.0 / 18.0;
}

fn cubic_far(t: f32) -> f32 {
  return (t * t) * (7.0 / 18.0 * t - 6.0 / 18.0);
}

fn cubic_texel(coord: vec2i, source_origin: vec2i, source_last: vec2i) -> vec4f {
  return textureLoad(imageTexture, clamp(source_origin + coord, source_origin, source_last), 0);
}

// Edge-clamped 4x4 Mitchell sample of the source rectangle at `pixel_center`, matching
// tiny-skia's inverse texel mapping and 16-tap weight accumulation.
fn sample_cubic(pixel_center: vec2f) -> vec4f {
  let texture_size = vec2i(textureDimensions(imageTexture));
  let source_min = uniforms.srcRect.xy * vec2f(texture_size);
  let source_max = uniforms.srcRect.zw * vec2f(texture_size);
  let source_origin = clamp(vec2i(floor(source_min + vec2f(0.5))), vec2i(0),
                            texture_size - vec2i(1));
  let source_size = max(vec2i(floor(source_max - source_min + vec2f(0.5))), vec2i(1));
  let source_last = min(source_origin + source_size, texture_size) - vec2i(1);
  let row_x = uniforms.texelFromTargetX;
  let row_y = uniforms.texelFromTargetY;
  let coord = vec2f(pixel_center.x * row_x.x + (pixel_center.y * row_x.y + row_x.z),
                    pixel_center.x * row_y.x + (pixel_center.y * row_y.y + row_y.z)) -
              vec2f(source_origin);
  let fx = (coord.x + 0.5) - floor(coord.x + 0.5);
  let fy = (coord.y + 0.5) - floor(coord.y + 0.5);
  let wx = vec4f(cubic_far(1.0 - fx), cubic_near(1.0 - fx),
                 cubic_near(fx), cubic_far(fx));
  let wy = vec4f(cubic_far(1.0 - fy), cubic_near(1.0 - fy),
                 cubic_near(fy), cubic_far(fy));
  let xs = vec4i(i32(floor(coord.x - 1.5)), i32(floor(coord.x - 0.5)),
                 i32(floor(coord.x + 0.5)), i32(floor(coord.x + 1.5)));
  let ys = vec4i(i32(floor(coord.y - 1.5)), i32(floor(coord.y - 0.5)),
                 i32(floor(coord.y + 0.5)), i32(floor(coord.y + 1.5)));
  var result = vec4f(0.0);
  result = result + cubic_texel(vec2i(xs.x, ys.x), source_origin, source_last) * (wx.x * wy.x);
  result = result + cubic_texel(vec2i(xs.y, ys.x), source_origin, source_last) * (wx.y * wy.x);
  result = result + cubic_texel(vec2i(xs.z, ys.x), source_origin, source_last) * (wx.z * wy.x);
  result = result + cubic_texel(vec2i(xs.w, ys.x), source_origin, source_last) * (wx.w * wy.x);
  result = result + cubic_texel(vec2i(xs.x, ys.y), source_origin, source_last) * (wx.x * wy.y);
  result = result + cubic_texel(vec2i(xs.y, ys.y), source_origin, source_last) * (wx.y * wy.y);
  result = result + cubic_texel(vec2i(xs.z, ys.y), source_origin, source_last) * (wx.z * wy.y);
  result = result + cubic_texel(vec2i(xs.w, ys.y), source_origin, source_last) * (wx.w * wy.y);
  result = result + cubic_texel(vec2i(xs.x, ys.z), source_origin, source_last) * (wx.x * wy.z);
  result = result + cubic_texel(vec2i(xs.y, ys.z), source_origin, source_last) * (wx.y * wy.z);
  result = result + cubic_texel(vec2i(xs.z, ys.z), source_origin, source_last) * (wx.z * wy.z);
  result = result + cubic_texel(vec2i(xs.w, ys.z), source_origin, source_last) * (wx.w * wy.z);
  result = result + cubic_texel(vec2i(xs.x, ys.w), source_origin, source_last) * (wx.x * wy.w);
  result = result + cubic_texel(vec2i(xs.y, ys.w), source_origin, source_last) * (wx.y * wy.w);
  result = result + cubic_texel(vec2i(xs.z, ys.w), source_origin, source_last) * (wx.z * wy.w);
  result = result + cubic_texel(vec2i(xs.w, ys.w), source_origin, source_last) * (wx.w * wy.w);
  return result;
}

// The vertex shader uses `@builtin(vertex_index)` to pick one of the six
// corners of the quad - no vertex buffer is needed. Layout:
//
//   0: (0,0)   1: (1,0)   2: (0,1)
//   3: (1,0)   4: (1,1)   5: (0,1)
//
// Two triangles covering the unit square.

struct VertexOutput {
  @builtin(position) clip_pos: vec4f,
  @location(0) uv: vec2f,
};

@vertex
fn vs_main(@builtin(vertex_index) vid: u32) -> VertexOutput {
  // Lookup tables for the two triangles.
  var corners = array<vec2f, 6>(
    vec2f(0.0, 0.0),
    vec2f(1.0, 0.0),
    vec2f(0.0, 1.0),
    vec2f(1.0, 0.0),
    vec2f(1.0, 1.0),
    vec2f(0.0, 1.0),
  );
  let unit = corners[vid];

  // Map unit corner into target-pixel destination rectangle.
  var dest_pos = vec2f(
    mix(uniforms.destRect.x, uniforms.destRect.z, unit.x),
    mix(uniforms.destRect.y, uniforms.destRect.w, unit.y),
  );

  // Map unit corner into source UV rectangle for sampling.
  var src_uv = vec2f(
    mix(uniforms.srcRect.x, uniforms.srcRect.z, unit.x),
    mix(uniforms.srcRect.y, uniforms.srcRect.w, unit.y),
  );

  if (uniforms.dilateQuad != 0u) {
    let pixel_scale = vec2f(uniforms.targetSize.x * 0.5, -uniforms.targetSize.y * 0.5);
    let origin_pixel = (uniforms.mvp * vec4f(0.0, 0.0, 0.0, 1.0)).xy * pixel_scale;
    let x_axis = (uniforms.mvp * vec4f(1.0, 0.0, 0.0, 1.0)).xy * pixel_scale - origin_pixel;
    let y_axis = (uniforms.mvp * vec4f(0.0, 1.0, 0.0, 1.0)).xy * pixel_scale - origin_pixel;
    let det = x_axis.x * y_axis.y - x_axis.y * y_axis.x;
    let axis_scale = length(x_axis) * length(y_axis);
    if (axis_scale > 0.0 && axis_scale < 1e30 && abs(det) > axis_scale * 1e-6) {
      let inv_x = vec2f(y_axis.y, -x_axis.y) * (0.5 / det);
      let inv_y = vec2f(-y_axis.x, x_axis.x) * (0.5 / det);
      let expand = abs(inv_x) + abs(inv_y);
      let sign_unit = unit * 2.0 - vec2f(1.0);
      let dest_size = max(uniforms.destRect.zw - uniforms.destRect.xy, vec2f(1e-12));
      dest_pos = dest_pos + sign_unit * expand;
      src_uv = src_uv + sign_unit * (expand / dest_size) *
                        (uniforms.srcRect.zw - uniforms.srcRect.xy);
    }
  }

  var out: VertexOutput;
  out.clip_pos = uniforms.mvp * vec4f(dest_pos, 0.0, 1.0);
  out.uv = src_uv;
  return out;
}

// ============================================================================
// W3C Compositing 1 - mix-blend-mode formulas
// ============================================================================
//
// All blend functions `B(Cb, Cs)` operate on STRAIGHT-alpha RGB values.
// The final W3C composite is applied by `composite_with_blend` below:
//
//   Cs' = (1 - alphab) * Cs + alphab * B(Cb, Cs)           // blended source
//   Co  = alphas * Cs' + (1 - alphas) * alphab * Cb            // premultiplied output
//   alphao  = alphas + alphab - alphas * alphab                        // Porter-Duff "over"
//
// which reduces to ordinary source-over when `B(Cb, Cs) == Cs` (the
// Normal case). The host demultiplies both inputs inside
// `composite_with_blend` before calling any of the helpers below so
// these functions can use the straight-alpha formulas verbatim.
//
// Non-separable modes (hue, saturation, color, luminosity) get their
// own dedicated `blend_*_non_separable` helpers because they operate
// on the full RGB triple rather than per-channel.

fn blend_multiply(cb: vec3f, cs: vec3f) -> vec3f {
  return cb * cs;
}

fn blend_screen(cb: vec3f, cs: vec3f) -> vec3f {
  return cb + cs - cb * cs;
}

fn blend_hard_light(cb: vec3f, cs: vec3f) -> vec3f {
  // Overlay(cs, cb) = HardLight(cb, cs). Per W3C section9.1.7 the spec
  // definition is: if cs <= 0.5 then 2*cb*cs else Screen(cb, 2*cs - 1).
  let lo = 2.0 * cb * cs;
  let hi = vec3f(1.0) - 2.0 * (vec3f(1.0) - cb) * (vec3f(1.0) - cs);
  return select(hi, lo, cs <= vec3f(0.5));
}

fn blend_overlay(cb: vec3f, cs: vec3f) -> vec3f {
  // Overlay(cb, cs) = HardLight(cs, cb) - roles swapped.
  return blend_hard_light(cs, cb);
}

fn blend_darken(cb: vec3f, cs: vec3f) -> vec3f {
  return min(cb, cs);
}

fn blend_lighten(cb: vec3f, cs: vec3f) -> vec3f {
  return max(cb, cs);
}

fn blend_color_dodge_channel(cb: f32, cs: f32) -> f32 {
  if (cb == 0.0) {
    return 0.0;
  }
  if (cs >= 1.0) {
    return 1.0;
  }
  return min(1.0, cb / (1.0 - cs));
}

fn blend_color_dodge(cb: vec3f, cs: vec3f) -> vec3f {
  return vec3f(
    blend_color_dodge_channel(cb.x, cs.x),
    blend_color_dodge_channel(cb.y, cs.y),
    blend_color_dodge_channel(cb.z, cs.z),
  );
}

fn blend_color_burn_channel(cb: f32, cs: f32) -> f32 {
  if (cb >= 1.0) {
    return 1.0;
  }
  if (cs <= 0.0) {
    return 0.0;
  }
  return 1.0 - min(1.0, (1.0 - cb) / cs);
}

fn blend_color_burn(cb: vec3f, cs: vec3f) -> vec3f {
  return vec3f(
    blend_color_burn_channel(cb.x, cs.x),
    blend_color_burn_channel(cb.y, cs.y),
    blend_color_burn_channel(cb.z, cs.z),
  );
}

fn blend_soft_light_channel(cb: f32, cs: f32) -> f32 {
  // W3C Compositing 1 section9.1.9 soft-light.
  //
  //   if (cs <= 0.5):
  //     B = cb - (1 - 2*cs) * cb * (1 - cb)
  //   else:
  //     if (cb <= 0.25):
  //       D = ((16*cb - 12) * cb + 4) * cb
  //     else:
  //       D = sqrt(cb)
  //     B = cb + (2*cs - 1) * (D - cb)
  if (cs <= 0.5) {
    return cb - (1.0 - 2.0 * cs) * cb * (1.0 - cb);
  }
  var d: f32;
  if (cb <= 0.25) {
    d = ((16.0 * cb - 12.0) * cb + 4.0) * cb;
  } else {
    d = sqrt(cb);
  }
  return cb + (2.0 * cs - 1.0) * (d - cb);
}

fn blend_soft_light(cb: vec3f, cs: vec3f) -> vec3f {
  return vec3f(
    blend_soft_light_channel(cb.x, cs.x),
    blend_soft_light_channel(cb.y, cs.y),
    blend_soft_light_channel(cb.z, cs.z),
  );
}

fn blend_difference(cb: vec3f, cs: vec3f) -> vec3f {
  return abs(cb - cs);
}

fn blend_exclusion(cb: vec3f, cs: vec3f) -> vec3f {
  return cb + cs - 2.0 * cb * cs;
}

// --- Non-separable modes (HSL) --------------------------------------------
//
// Lum, Sat, SetLum, SetSat, ClipColor follow W3C Compositing 1 section9.2.
// The coefficients are the SVG / W3C spec values - NOT BT.709 - and are
// applied to STRAIGHT RGB.

fn lum_of(c: vec3f) -> f32 {
  return 0.3 * c.x + 0.59 * c.y + 0.11 * c.z;
}

fn clip_color(c_in: vec3f) -> vec3f {
  let l = lum_of(c_in);
  let n = min(c_in.x, min(c_in.y, c_in.z));
  let x = max(c_in.x, max(c_in.y, c_in.z));
  var c = c_in;
  if (n < 0.0) {
    c = l + ((c - l) * l) / (l - n);
  }
  if (x > 1.0) {
    c = l + ((c - l) * (1.0 - l)) / (x - l);
  }
  return c;
}

fn set_lum(c_in: vec3f, l: f32) -> vec3f {
  let d = l - lum_of(c_in);
  return clip_color(c_in + vec3f(d));
}

fn sat_of(c: vec3f) -> f32 {
  return max(c.x, max(c.y, c.z)) - min(c.x, min(c.y, c.z));
}

fn set_sat(c_in: vec3f, s: f32) -> vec3f {
  let cmax = max(c_in.x, max(c_in.y, c_in.z));
  let cmin = min(c_in.x, min(c_in.y, c_in.z));
  if (cmax > cmin) {
    return (c_in - vec3f(cmin)) * (s / (cmax - cmin));
  }
  return vec3f(0.0);
}

fn blend_hue(cb: vec3f, cs: vec3f) -> vec3f {
  return set_lum(set_sat(cs, sat_of(cb)), lum_of(cb));
}

fn blend_saturation(cb: vec3f, cs: vec3f) -> vec3f {
  return set_lum(set_sat(cb, sat_of(cs)), lum_of(cb));
}

fn blend_color(cb: vec3f, cs: vec3f) -> vec3f {
  return set_lum(cs, lum_of(cb));
}

fn blend_luminosity(cb: vec3f, cs: vec3f) -> vec3f {
  return set_lum(cb, lum_of(cs));
}

// Dispatch. The caller passes demultiplied `cb` / `cs` and gets back
// the blended straight-alpha RGB to plug into the Compositing-1
// composite equation.
fn apply_blend_fn(mode: u32, cb: vec3f, cs: vec3f) -> vec3f {
  switch (mode) {
    case 1u { return blend_multiply(cb, cs); }
    case 2u { return blend_screen(cb, cs); }
    case 3u { return blend_overlay(cb, cs); }
    case 4u { return blend_darken(cb, cs); }
    case 5u { return blend_lighten(cb, cs); }
    case 6u { return blend_color_dodge(cb, cs); }
    case 7u { return blend_color_burn(cb, cs); }
    case 8u { return blend_hard_light(cb, cs); }
    case 9u { return blend_soft_light(cb, cs); }
    case 10u { return blend_difference(cb, cs); }
    case 11u { return blend_exclusion(cb, cs); }
    case 12u { return blend_hue(cb, cs); }
    case 13u { return blend_saturation(cb, cs); }
    case 14u { return blend_color(cb, cs); }
    case 15u { return blend_luminosity(cb, cs); }
    default { return cs; }
  }
}

fn composite_with_blend(mode: u32, src_pm: vec4f, dst_pm: vec4f) -> vec4f {
  // Compositing Level 2 plus-lighter adds the already-premultiplied colors and alpha. Group
  // opacity has already scaled src_pm before this call.
  if (mode == 16u) {
    return clamp((src_pm + dst_pm), vec4f(0.0), vec4f(1.0));
  }
  // Demultiply both sides so the blend formulas see straight-alpha
  // inputs. Skip the divide when alpha is zero so we don't emit NaN.
  var cs = vec3f(0.0);
  if (src_pm.a > 0.0) {
    cs = src_pm.rgb / src_pm.a;
  }
  var cb = vec3f(0.0);
  if (dst_pm.a > 0.0) {
    cb = dst_pm.rgb / dst_pm.a;
  }
  let as_ = src_pm.a;
  let ab = dst_pm.a;

  let blended = apply_blend_fn(mode, cb, cs);

  // Blended source colour per Compositing 1 section5.8.
  let cs_prime = (1.0 - ab) * cs + ab * blended;

  // Porter-Duff `over` with the blended source, emitting a
  // premultiplied result:
  //   co = alphas * Cs' + (1 - alphas) * alphab * Cb
  //   alphao = alphas + alphab - alphas * alphab
  let co = as_ * cs_prime + (1.0 - as_) * ab * cb;
  let ao = as_ + ab - as_ * ab;
  return vec4f(co, ao);
}

fn mask_srgb_to_linear(srgb: vec3f) -> vec3f {
  return select(srgb / vec3f(12.92),
                pow((srgb + vec3f(0.055)) / vec3f(1.055), vec3f(2.4)),
                srgb > vec3f(0.04045));
}

@fragment
fn fs_main(in: VertexOutput) -> @location(0) vec4f {
  var sampled: vec4f;
  if (uniforms.samplingMode == 2u) {
    sampled = sample_pixelated(in.uv);
  } else if (uniforms.samplingMode == 1u) {
    sampled = sample_nearest(in.clip_pos.xy);
  } else if (uniforms.samplingMode == 4u) {
    sampled = sample_anchored(in.clip_pos.xy);
  } else if (uniforms.samplingMode == 3u) {
    // Cubic lobes leave [0, 1]. Like tiny-skia, clamp each channel only, so premultiplied color
    // may exceed alpha.
    sampled = clamp(sample_cubic(in.clip_pos.xy), vec4f(0.0), vec4f(1.0));
  } else {
    sampled = sample_bilinear(in.clip_pos.xy);
  }

  // Base colour - premultiplied by the pipeline's blend expectations.
  var color: vec4f;
  if (uniforms.sourceIsPremult != 0u) {
    // Source is already premultiplied. Just scale the whole texel by
    // the external opacity so the output stays premultiplied and
    // composites correctly through the pipeline's source-over blend.
    color = sampled * uniforms.opacity;
  } else {
    // The uploaded texture stores straight-alpha RGBA8. Premultiply by
    // (alpha * opacity) so the fragment matches the pipeline's
    // premultiplied-source-over blend state.
    let a = sampled.a * uniforms.opacity;
    color = vec4f(sampled.rgb * a, a);
  }

  if (uniforms.hasClipMask != 0u) {
    let clipCoverage = clip_mask_coverage(in.clip_pos.xy);
    color = color * clipCoverage;
  }
  if (uniforms.hasClipPolygon != 0u) {
    color = color * polygon_clip_coverage(in.clip_pos.xy);
  } else if (uniforms.hasFractionalClip != 0u) {
    color = color * fractional_clip_coverage(in.clip_pos.xy);
  }

  if (uniforms.blendMode != 0u) {
    // `mix-blend-mode`. `color` is the layer being composited
    // (premultiplied), `dstSnapshotTexture` is the frozen parent
    // target captured before the blend blit pass. The fragment
    // already includes the parent pixel. The composite pipeline
    // disables fixed-function blending so this value lands verbatim.
    let dstSample = textureSample(dstSnapshotTexture, imageSampler, in.uv);
    return composite_with_blend(uniforms.blendMode, color, dstSample);
  }

  if (uniforms.maskMode != 0u) {
    let maskSample = textureSample(maskTexture, imageSampler, in.uv);
    var maskValue = maskSample.a;

    // SVG `<mask>` luminance. tiny-skia's mask.rs computes
    //   luma = 0.2126*R + 0.7152*G + 0.0722*B   (BT.709, on STRAIGHT RGB)
    //   mask_value = luma * alpha
    // Working on premultiplied input, `r_premult = r_straight * a`, so:
    //   0.2126*R_pm + 0.7152*G_pm + 0.0722*B_pm
    //     = a * (0.2126*R + 0.7152*G + 0.0722*B)
    //     = luma * a = mask_value
    // exactly the tiny-skia formula - no division, no branching.
    if (uniforms.maskMode == 1u) {
      maskValue = maskSample.r * 0.2126
                + maskSample.g * 0.7152
                + maskSample.b * 0.0722;
    } else if (uniforms.maskMode == 3u) {
      maskValue = 0.0;
      if (maskSample.a > 0.0) {
        let straightRgb = clamp(maskSample.rgb / maskSample.a, vec3f(0.0), vec3f(1.0));
        let linearRgb = mask_srgb_to_linear(straightRgb);
        maskValue = dot(linearRgb, vec3f(0.2126, 0.7152, 0.0722)) * maskSample.a;
      }
    }

    // Honour the `<mask>` element's x/y/width/height attributes by
    // discarding anything outside the bounds rectangle in target-
    // pixel space (the pipeline's `@builtin(position)` is in
    // framebuffer coords, matching how the host computes the rect).
    if (uniforms.applyMaskBounds != 0u) {
      let px = in.clip_pos.xy;
      if (px.x < uniforms.maskBounds.x || px.x >= uniforms.maskBounds.z ||
          px.y < uniforms.maskBounds.y || px.y >= uniforms.maskBounds.w) {
        return vec4f(0.0);
      }
    }

    // `color` is already premultiplied; multiplying the whole texel
    // by a scalar mask value keeps that invariant and matches
    // tinyskia's `applyMask` (which uses premultiplied blend-in).
    // Quantize to 8-bit UNORM before blending so direct whole-frame
    // blends and compositor segment/layer blits (which store the masked
    // result in an RGBA8Unorm intermediate texture) match on GPUs whose
    // blend unit retains sub-8-bit source precision.
    return floor(clamp(color * maskValue, vec4f(0.0), vec4f(1.0)) * 255.0 + 0.5) / 255.0;
  }

  return color;
}
)wgsl"};
}  // namespace donner::gpu::shader::programs
