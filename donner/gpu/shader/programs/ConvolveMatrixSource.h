#pragma once
/// @file
/// Authored WGSL for SVG matrix convolution.

#include "donner/gpu/shader/wgsl/Compiler.h"

namespace donner::gpu::shader::programs {

/// Matrix convolution over a runtime-sized coefficient array and sampled input image.
inline constexpr wgsl::SourceText kConvolveMatrixSource = R"wgsl(
struct ConvolveMatrixParams {
  orderX: i32,
  orderY: i32,
  targetX: i32,
  targetY: i32,
  divisor: f32,
  bias: f32,
  edgeMode: u32,
  preserveAlpha: u32,
  wrapLeft: i32,
  wrapTop: i32,
  wrapWidth: i32,
  wrapHeight: i32,
  kernelUnitLengthX: f32,
  kernelUnitLengthY: f32,
  pad0: u32,
  pad1: u32,
}

@group(0) @binding(0) var inputTexture: texture_2d<f32>;
@group(0) @binding(1) var outputTexture: texture_storage_2d<rgba32float, write>;
@group(0) @binding(2) var<storage, read> params: ConvolveMatrixParams;
@group(0) @binding(3) var<storage, read> coefficients: array<f32>;

fn sampleEdge(coord: vec2<i32>, size: vec2<i32>) -> vec4<f32> {
  if ((params.edgeMode == 0u)) {
    let clamped = clamp(coord, vec2<i32>(0i), (size - vec2<i32>(1i)));
    return textureLoad(inputTexture, clamped, 0i);
  }
  if ((params.edgeMode == 1u)) {
    var origin = vec2<i32>(0i);
    var extent = size;
    if ((params.wrapWidth >= 0i)) {
      origin = vec2<i32>(params.wrapLeft, params.wrapTop);
      extent = vec2<i32>(params.wrapWidth, params.wrapHeight);
    }
    if (any((extent <= vec2<i32>(0i)))) {
      return vec4<f32>(0f);
    }
    let relative = (coord - origin);
    let wrapped = vec2<i32>((((relative.x % extent.x) + extent.x) % extent.x), (((relative.y % extent.y) + extent.y) % extent.y));
    return textureLoad(inputTexture, (origin + wrapped), 0i);
  }
  if ((any((coord < vec2<i32>(0i))) || any((coord >= size)))) {
    return vec4<f32>(0f);
  }
  return textureLoad(inputTexture, coord, 0i);
}

fn sampleBilinear(pos: vec2<f32>, size: vec2<i32>) -> vec4<f32> {
  let baseFloat = floor(pos);
  let base = vec2<i32>(baseFloat);
  let weight = (pos - baseFloat);
  let topLeft = sampleEdge(base, size);
  if (((weight.x == 0f) && (weight.y == 0f))) {
    return topLeft;
  }
  let topRight = sampleEdge((base + vec2<i32>(1i, 0i)), size);
  let bottomLeft = sampleEdge((base + vec2<i32>(0i, 1i)), size);
  let bottomRight = sampleEdge((base + vec2<i32>(1i, 1i)), size);
  let top = (topLeft + (weight.x * (topRight - topLeft)));
  let bottom = (bottomLeft + (weight.x * (bottomRight - bottomLeft)));
  return (top + (weight.y * (bottom - top)));
}

@compute @workgroup_size(8, 8, 1)
fn cs_main(@builtin(global_invocation_id) gid: vec3<u32>) {
  let extent = textureDimensions(outputTexture);
  if (((gid.x >= extent.x) || (gid.y >= extent.y))) {
    return;
  }
  let coord = vec2<i32>(gid.xy);
  let size = vec2<i32>(textureDimensions(inputTexture));
  let step = vec2<f32>(params.kernelUnitLengthX, params.kernelUnitLengthY);
  let defaultStep = ((step.x == 1f) && (step.y == 1f));
  var sumRgb: vec3<f32> = vec3<f32>(0f);
  var sumAlpha: f32 = 0f;
  let lastCoefficient = ((params.orderX * params.orderY) - 1i);
  for (var j: i32 = 0i; (j < params.orderY); j = (j + 1i)) {
    for (var i: i32 = 0i; (i < params.orderX); i = (i + 1i)) {
      var source: vec4<f32> = vec4<f32>(0f);
      if (defaultStep) {
        let sourceCoord = (coord + vec2<i32>((i - params.targetX), (j - params.targetY)));
        source = sampleEdge(sourceCoord, size);
      } else {
        let offset = (vec2<f32>(f32((i - params.targetX)), f32((j - params.targetY))) * step);
        source = sampleBilinear((vec2<f32>(coord) + offset), size);
      }
      let kernelIndex = ((((params.orderY - 1i) - j) * params.orderX) + ((params.orderX - 1i) - i));
      let coefficient = coefficients[clamp(kernelIndex, 0i, lastCoefficient)];
      if (((params.preserveAlpha == 1u) && (source.w > 0f))) {
        sumRgb = (sumRgb + ((source.xyz / source.w) * coefficient));
      } else {
        sumRgb = (sumRgb + (source.xyz * coefficient));
      }
      sumAlpha = (sumAlpha + (source.w * coefficient));
    }
  }
  let sourceAlpha = textureLoad(inputTexture, coord, 0i).w;
  var result: vec4<f32> = vec4<f32>(0f);
  if ((params.preserveAlpha == 1u)) {
    let straightRgb = clamp(((sumRgb / params.divisor) + vec3<f32>(params.bias)), vec3<f32>(0f), vec3<f32>(1f));
    result = vec4<f32>((straightRgb * sourceAlpha), sourceAlpha);
  } else {
    let rawAlpha = ((sumAlpha / params.divisor) + params.bias);
    let outputAlpha = clamp(rawAlpha, 0f, 1f);
    let colorBias = (params.bias * rawAlpha);
    let outputRgb = clamp(((sumRgb / params.divisor) + vec3<f32>(colorBias)), vec3<f32>(0f), vec3<f32>(outputAlpha));
    result = vec4<f32>(outputRgb, outputAlpha);
  }
  textureStore(outputTexture, coord, clamp(result, vec4<f32>(0f), vec4<f32>(1f)));
}
)wgsl";

}  // namespace donner::gpu::shader::programs
