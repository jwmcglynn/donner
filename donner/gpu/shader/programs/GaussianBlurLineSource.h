#pragma once
/// @file
/// Authored WGSL source for line-wise running-sum box blur.

#include "donner/gpu/shader/wgsl/Compiler.h"

namespace donner::gpu::shader::programs {

/// Authored WGSL source for exact running-sum box and transparent cascade blur passes.
inline constexpr wgsl::SourceText kGaussianBlurLineSource = R"wgsl(
struct BlurParams {
  stdDeviation: f32,
  axis: u32,
  edgeMode: u32,
  kernelType: u32,
  boxLeft: i32,
  boxRight: i32,
  clipMin: vec2<i32>,
  clipMax: vec2<i32>,
  clipActive: u32,
  pad: u32,
}

const kKernelBox: u32 = 1u;
const kKernelBoxCascade: u32 = 2u;
const kEdgeTransparent: u32 = 0u;
const kEdgeDuplicate: u32 = 1u;
const kMaximumBoxWindow: u32 = 481u;

@group(0) @binding(0) var inputTexture: texture_2d<f32>;
@group(0) @binding(1) var outputTexture: texture_storage_2d<rgba32float, write>;
@group(0) @binding(2) var<uniform> params: BlurParams;

fn lineCoord(position: i32, line: i32, horizontal: bool) -> vec2<i32> {
  return select(vec2<i32>(line, position), vec2<i32>(position, line), horizontal);
}

fn applyClip(coord: vec2<i32>, value: vec4<f32>) -> vec4<f32> {
  if ((params.clipActive == 1u)) {
    if ((any((coord < params.clipMin)) || any((coord >= params.clipMax)))) {
      return vec4<f32>(0f, 0f, 0f, 0f);
    }
  }
  return clamp(value, vec4<f32>(0f, 0f, 0f, 0f), vec4<f32>(1f, 1f, 1f, 1f));
}

fn sampleLine(position: i32, line: i32, horizontal: bool, lineLength: i32) -> vec4<f32> {
  if ((params.edgeMode == kEdgeTransparent)) {
    if (((position < 0i) || (position >= lineLength))) {
      return vec4<f32>(0f, 0f, 0f, 0f);
    }
    return textureLoad(inputTexture, lineCoord(position, line, horizontal), 0i);
  }
  if ((params.edgeMode == kEdgeDuplicate)) {
    let clamped = clamp(position, 0i, (lineLength - 1i));
    return textureLoad(inputTexture, lineCoord(clamped, line, horizontal), 0i);
  }
  let wrapped = (((position % lineLength) + lineLength) % lineLength);
  return textureLoad(inputTexture, lineCoord(wrapped, line, horizontal), 0i);
}

fn pairCount(index: i32, narrow: i32, span: i32) -> i32 {
  return max(0i, min(min((index + 1i), (span - index)), narrow));
}

fn pairCountPrefix(terms: i32, narrow: i32, wide: i32) -> i32 {
  let span = ((narrow + wide) - 1i);
  if ((terms <= 0i)) {
    return 0i;
  }
  if ((terms >= span)) {
    return (narrow * wide);
  }
  if ((terms < narrow)) {
    return ((terms * (terms + 1i)) / 2i);
  }
  if ((terms <= wide)) {
    return ((((narrow - 1i) * narrow) / 2i) + ((terms - (narrow - 1i)) * narrow));
  }
  let rest = (span - terms);
  return ((narrow * wide) - ((rest * (rest + 1i)) / 2i));
}

// A line can start at a different halo in each tile. Floating-point recurrence would retain
// roundoff from samples that have already left the window. Accumulate quantized samples exactly
// so the same neighborhood always yields the same result. An 8-bit channel has 64 substeps and
// both a two-box sum and a single weighted input fit u32 (16320 * 481 * 481 < 2^32).
const kLineScale: f32 = 16320f;

fn fixedSample(position: i32, line: i32, horizontal: bool, lineLength: i32) -> vec4<u32> {
  let s = clamp(sampleLine(position, line, horizontal, lineLength),
                vec4<f32>(0f), vec4<f32>(1f));
  return vec4<u32>((s * kLineScale) + vec4<f32>(0.5f));
}

// Three boxes need up to 41 bits per channel. Propagate a base-65536 carry; adding the
// bias before subtraction makes both the carry and borrow explicit without underflow.
struct WideSum {
  low: vec4<u32>,
  high: vec4<u32>,
}

fn advanceSum(value: WideSum, leaving: vec4<u32>, entering: vec4<u32>) -> WideSum {
  let radix = vec4<u32>(65536u);
  let mask = vec4<u32>(65535u);
  let bits = vec4<u32>(16u);
  let one = vec4<u32>(1u);
  let low = (((value.low + radix) + (entering & mask)) - (leaving & mask));
  let high = (((value.high + (entering >> bits)) + (low >> bits)) -
              (one + (leaving >> bits)));
  return WideSum((low & mask), high);
}

fn resolveSum(value: WideSum) -> vec4<f32> {
  return ((vec4<f32>(value.high) * 65536f) + vec4<f32>(value.low));
}

fn firstSumAt(center: i32, line: i32, horizontal: bool, lineLength: i32) -> vec4<u32> {
  let half = (params.boxLeft / 2i);
  let even = ((params.boxLeft % 2i) == 0i);
  let right = select(half, (half - 1i), even);
  var result = vec4<u32>(0u);
  for (var tap = (center - half); (tap <= (center + right)); tap = (tap + 1i)) {
    result = (result + fixedSample(tap, line, horizontal, lineLength));
  }
  return result;
}

fn secondSumAt(center: i32, line: i32, horizontal: bool, lineLength: i32) -> vec4<u32> {
  let half = (params.boxLeft / 2i);
  let even = ((params.boxLeft % 2i) == 0i);
  let firstRight = select(half, (half - 1i), even);
  let secondLeft = select(half, (half - 1i), even);
  let firstTap = (-(half + secondLeft));
  let lastTap = (firstRight + half);
  var result = vec4<u32>(0u);
  for (var tap = firstTap; (tap <= lastTap); tap = (tap + 1i)) {
    let lowestSecond = max((-secondLeft), (tap - firstRight));
    let highestSecond = min(half, (tap + half));
    let weight = max(0i, ((highestSecond - lowestSecond) + 1i));
    result =
        (result + (fixedSample((center + tap), line, horizontal, lineLength) * u32(weight)));
  }
  return result;
}

fn cascadeSumAtZero(line: i32, horizontal: bool, lineLength: i32) -> WideSum {
  let half = (params.boxLeft / 2i);
  let even = ((params.boxLeft % 2i) == 0i);
  let firstRight = select(half, (half - 1i), even);
  let secondLeft = select(half, (half - 1i), even);
  let secondWidth = ((secondLeft + half) + 1i);
  let thirdWidth = ((half + half) + 1i);
  let narrow = min(secondWidth, thirdWidth);
  let wide = max(secondWidth, thirdWidth);
  let span = ((narrow + wide) - 1i);
  let lowestPair = (-(secondLeft + half));
  let firstTap = (-((half + secondLeft) + half));
  let lastTap = ((firstRight + half) + half);
  var weight =
      (pairCountPrefix((((firstTap + half) - lowestPair) + 1i), narrow, wide) -
       pairCountPrefix(((firstTap - firstRight) - lowestPair), narrow, wide));
  var result = WideSum(vec4<u32>(0u), vec4<u32>(0u));
  for (var tap = firstTap; (tap <= lastTap); tap = (tap + 1i)) {
    let weighted = (fixedSample(tap, line, horizontal, lineLength) * u32(weight));
    result = advanceSum(result, vec4<u32>(0u), weighted);
    weight = ((weight + pairCount((((tap + half) + 1i) - lowestPair), narrow, span)) -
              pairCount(((tap - firstRight) - lowestPair), narrow, span));
  }
  return result;
}

fn validLineKernel() -> bool {
  if ((params.kernelType == kKernelBoxCascade)) {
    return ((params.edgeMode == kEdgeTransparent) && (params.boxLeft >= 2i) &&
            (u32(params.boxLeft) <= kMaximumBoxWindow));
  }
  return ((params.kernelType == kKernelBox) && (params.boxLeft >= 0i) &&
          (params.boxRight >= 0i) &&
          (u32((params.boxLeft + params.boxRight) + 1i) <= kMaximumBoxWindow));
}

fn initialBoxSum(line: i32, horizontal: bool, lineLength: i32) -> vec4<u32> {
  var sum = vec4<u32>(0u);
  for (var tap = (-params.boxLeft); (tap <= params.boxRight); tap = (tap + 1i)) {
    sum = (sum + fixedSample(tap, line, horizontal, lineLength));
  }
  return sum;
}

@compute @workgroup_size(1, 1, 1)
fn cs_main(@builtin(global_invocation_id) gid: vec3<u32>) {
  let size = vec2<i32>(textureDimensions(inputTexture));
  let horizontal = (params.axis == 0u);
  let line = select(i32(gid.x), i32(gid.y), horizontal);
  let lineCount = select(size.x, size.y, horizontal);
  let lineLength = select(size.y, size.x, horizontal);
  if (((line >= lineCount) || (!validLineKernel()))) {
    return;
  }
  if ((params.kernelType == kKernelBoxCascade)) {
    let window = params.boxLeft;
    let half = (window / 2i);
    let even = ((window % 2i) == 0i);
    let firstLeft = half;
    let firstRight = select(half, (half - 1i), even);
    let secondLeft = select(half, (half - 1i), even);
    let secondRight = half;
    let thirdLeft = half;
    let thirdRight = half;
    let secondWidth = ((secondLeft + secondRight) + 1i);
    let thirdWidth = ((thirdLeft + thirdRight) + 1i);
    let scale =
        (1f / ((f32(((firstLeft + firstRight) + 1i)) * f32(secondWidth)) * f32(thirdWidth)));

    let leftSecondCenter = (-thirdLeft);
    let rightSecondCenter = (thirdRight + 1i);
    let leftLeavingFirstCenter = (leftSecondCenter - secondLeft);
    let leftEnteringFirstCenter = ((leftSecondCenter + secondRight) + 1i);
    let rightLeavingFirstCenter = (rightSecondCenter - secondLeft);
    let rightEnteringFirstCenter = ((rightSecondCenter + secondRight) + 1i);
    var cascadeSum = cascadeSumAtZero(line, horizontal, lineLength);
    var leftSecondSum = secondSumAt(leftSecondCenter, line, horizontal, lineLength);
    var rightSecondSum = secondSumAt(rightSecondCenter, line, horizontal, lineLength);
    var leftLeavingFirstSum =
        firstSumAt(leftLeavingFirstCenter, line, horizontal, lineLength);
    var leftEnteringFirstSum =
        firstSumAt(leftEnteringFirstCenter, line, horizontal, lineLength);
    var rightLeavingFirstSum = vec4<u32>(0u);
    if (even) {
      rightLeavingFirstSum =
          firstSumAt(rightLeavingFirstCenter, line, horizontal, lineLength);
    }
    var rightEnteringFirstSum =
        firstSumAt(rightEnteringFirstCenter, line, horizontal, lineLength);

    for (var position = 0i; (position < lineLength); position = (position + 1i)) {
      let coord = lineCoord(position, line, horizontal);
      textureStore(outputTexture, coord, applyClip(coord, (resolveSum(cascadeSum) * (scale / kLineScale))));
      if (((position + 1i) < lineLength)) {
        cascadeSum = advanceSum(cascadeSum, leftSecondSum, rightSecondSum);
        leftSecondSum = ((leftSecondSum - leftLeavingFirstSum) + leftEnteringFirstSum);
        let rightLeavingSum = select(leftEnteringFirstSum, rightLeavingFirstSum, even);
        rightSecondSum = ((rightSecondSum - rightLeavingSum) + rightEnteringFirstSum);

        leftLeavingFirstSum =
            ((leftLeavingFirstSum -
              fixedSample(((position + leftLeavingFirstCenter) - firstLeft), line, horizontal,
                         lineLength)) +
             fixedSample((((position + leftLeavingFirstCenter) + firstRight) + 1i), line,
                        horizontal, lineLength));
        leftEnteringFirstSum =
            ((leftEnteringFirstSum -
              fixedSample(((position + leftEnteringFirstCenter) - firstLeft), line, horizontal,
                         lineLength)) +
             fixedSample((((position + leftEnteringFirstCenter) + firstRight) + 1i), line,
                        horizontal, lineLength));
        if (even) {
          rightLeavingFirstSum =
              ((rightLeavingFirstSum -
                fixedSample(((position + rightLeavingFirstCenter) - firstLeft), line, horizontal,
                           lineLength)) +
               fixedSample((((position + rightLeavingFirstCenter) + firstRight) + 1i), line,
                          horizontal, lineLength));
        }
        rightEnteringFirstSum =
            ((rightEnteringFirstSum -
              fixedSample(((position + rightEnteringFirstCenter) - firstLeft), line, horizontal,
                         lineLength)) +
             fixedSample((((position + rightEnteringFirstCenter) + firstRight) + 1i), line,
                        horizontal, lineLength));
      }
    }
    return;
  }
  let width = ((params.boxLeft + params.boxRight) + 1i);
  var sum = initialBoxSum(line, horizontal, lineLength);
  for (var position = 0i; (position < lineLength); position = (position + 1i)) {
    let coord = lineCoord(position, line, horizontal);
    textureStore(outputTexture, coord, applyClip(coord, (vec4<f32>(sum) / (f32(width) * kLineScale))));
    if (((position + 1i) < lineLength)) {
      sum = ((sum - fixedSample((position - params.boxLeft), line, horizontal, lineLength)) +
             fixedSample(((position + params.boxRight) + 1i), line, horizontal, lineLength));
    }
  }
}
)wgsl";

}  // namespace donner::gpu::shader::programs
