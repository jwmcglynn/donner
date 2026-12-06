#pragma once
/// @file
/// Authoritative WGSL for feTile.
#include "donner/gpu/shader/wgsl/Compiler.h"
namespace donner::gpu::shader::programs {
/// Authoritative WGSL for feTile.
inline constexpr wgsl::SourceText kTileSource{R"wgsl(struct TileParams {
  srcX: i32,
  srcY: i32,
  srcW: i32,
  srcH: i32,
  invA: f32,
  invB: f32,
  invC: f32,
  invD: f32,
  invE: f32,
  invF: f32,
  stepXX: f32,
  stepXY: f32,
  stepYX: f32,
  stepYY: f32,
  userX0: f32,
  userY0: f32,
  userW: f32,
  userH: f32,
  transformed: u32,
  pad0: u32,
}

@group(0) @binding(0) var inputTexture: texture_2d<f32>;
@group(0) @binding(1) var outputTexture: texture_storage_2d<rgba32float, write>;
@group(0) @binding(2) var<uniform> params: TileParams;

fn isInsideUserSubregion(px: i32, py: i32) -> bool {
  let cx = (f32(px) + 0.5f);
  let cy = (f32(py) + 0.5f);
  let ux = (((params.invA * cx) + (params.invC * cy)) + params.invE);
  let uy = (((params.invB * cx) + (params.invD * cy)) + params.invF);
  return ((((ux >= params.userX0) && (ux < (params.userX0 + params.userW))) && (uy >= params.userY0)) && (uy < (params.userY0 + params.userH)));
}

fn loadInput(px: i32, py: i32, inputSize: vec2<i32>) -> vec4<f32> {
  if ((((px < 0i) || (py < 0i)) || (px >= inputSize.x)) || (py >= inputSize.y)) {
    return vec4<f32>(0f, 0f, 0f, 0f);
  }
  return textureLoad(inputTexture, vec2<i32>(px, py), 0i);
}

fn sampleTransformedTile(coord: vec2<i32>, inputSize: vec2<i32>) -> vec4<f32> {
  if (((params.userW <= 0f) || (params.userH <= 0f))) {
    return vec4<f32>(0f, 0f, 0f, 0f);
  }
  let centerX = (f32(coord.x) + 0.5f);
  let centerY = (f32(coord.y) + 0.5f);
  let userX = (((params.invA * centerX) + (params.invC * centerY)) + params.invE);
  let userY = (((params.invB * centerX) + (params.invD * centerY)) + params.invF);
  let tileCol = floor(((userX - params.userX0) / params.userW));
  let tileRow = floor(((userY - params.userY0) / params.userH));
  let sampleX = ((centerX - (tileCol * params.stepXX)) - (tileRow * params.stepYX));
  let sampleY = ((centerY - (tileCol * params.stepXY)) - (tileRow * params.stepYY));
  let baseX = floor((sampleX - 0.5f));
  let baseY = floor((sampleY - 0.5f));
  let fx = ((sampleX - 0.5f) - baseX);
  let fy = ((sampleY - 0.5f) - baseY);
  let ix0 = i32(baseX);
  let iy0 = i32(baseY);
  let ix1 = (ix0 + 1i);
  let iy1 = (iy0 + 1i);
  let w00 = ((1f - fx) * (1f - fy));
  let w10 = (fx * (1f - fy));
  let w01 = ((1f - fx) * fy);
  let w11 = (fx * fy);
  var accum = vec4<f32>(0f, 0f, 0f, 0f);
  var totalWeight: f32 = 0f;
  if (isInsideUserSubregion(ix0, iy0)) {
    accum = (accum + (loadInput(ix0, iy0, inputSize) * w00));
    totalWeight = (totalWeight + w00);
  }
  if (isInsideUserSubregion(ix1, iy0)) {
    accum = (accum + (loadInput(ix1, iy0, inputSize) * w10));
    totalWeight = (totalWeight + w10);
  }
  if (isInsideUserSubregion(ix0, iy1)) {
    accum = (accum + (loadInput(ix0, iy1, inputSize) * w01));
    totalWeight = (totalWeight + w01);
  }
  if (isInsideUserSubregion(ix1, iy1)) {
    accum = (accum + (loadInput(ix1, iy1, inputSize) * w11));
    totalWeight = (totalWeight + w11);
  }
  if ((totalWeight > 0f)) {
    return (accum * (1f / totalWeight));
  }
  let nx = i32(floor(sampleX));
  let ny = i32(floor(sampleY));
  if (isInsideUserSubregion(nx, ny)) {
    return loadInput(nx, ny, inputSize);
  }
  return vec4<f32>(0f, 0f, 0f, 0f);
}

@compute @workgroup_size(8, 8, 1)
fn cs_main(@builtin(global_invocation_id) gid: vec3<u32>) {
  let size = textureDimensions(outputTexture);
  if (((gid.x >= size.x) || (gid.y >= size.y))) {
    return;
  }
  let coord = vec2<i32>(gid.xy);
  let inputSize = vec2<i32>(textureDimensions(inputTexture));
  if ((params.transformed != 0u)) {
    textureStore(outputTexture, coord, sampleTransformedTile(coord, inputSize));
    return;
  }
  if (((params.srcW <= 0i) || (params.srcH <= 0i))) {
    textureStore(outputTexture, coord, vec4<f32>(0f, 0f, 0f, 0f));
    return;
  }
  let sampleCoord = vec2<i32>((((((coord.x - params.srcX) % params.srcW) + params.srcW) % params.srcW) + params.srcX), (((((coord.y - params.srcY) % params.srcH) + params.srcH) % params.srcH) + params.srcY));
  let clamped = clamp(sampleCoord, vec2<i32>(0i, 0i), (inputSize - vec2<i32>(1i, 1i)));
  textureStore(outputTexture, coord, textureLoad(inputTexture, clamped, 0i));
}
)wgsl"};
}  // namespace donner::gpu::shader::programs
