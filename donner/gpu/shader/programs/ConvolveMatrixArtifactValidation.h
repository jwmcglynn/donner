#pragma once
/// @file
/// Compile-time host-layout checks shared by convolution projections.

#include "donner/gpu/shader/programs/ConvolveMatrix.h"

namespace donner::gpu::shader::programs {

/// Checks every source field and resource against the admitted host interface.
/// @tparam shader Static reflected shader interface.
template <const CompiledShaderView& shader>
consteval bool ValidateConvolveMatrixArtifact() {
  constexpr const ShaderResource* params = shader.resource("params");
  constexpr const ShaderResource* input = shader.resource("inputTexture");
  constexpr const ShaderResource* output = shader.resource("outputTexture");
  constexpr const ShaderResource* coefficients = shader.resource("coefficients");
  static_assert(shader.resources.size() == 4);
  static_assert(params != nullptr);
  static_assert(input != nullptr);
  static_assert(output != nullptr);
  static_assert(coefficients != nullptr);
  static_assert(params->type == BindingType::ReadOnlyStorageBuffer);
  static_assert(input->type == BindingType::SampledTexture2dUnfilterableFloat);
  static_assert(output->type == BindingType::WriteOnlyStorageTexture2d);
  static_assert(params->minSizeBytes == sizeof(ConvolveMatrixParams));
  static_assert(params->alignmentBytes == alignof(ConvolveMatrixParams));
  static_assert(params->memberCount == 16);
  static_assert(coefficients->type == BindingType::ReadOnlyStorageBuffer);
  static_assert(coefficients->runtimeArrayStrideBytes == sizeof(float));
  static_assert(coefficients->minSizeBytes == sizeof(float));
  static_assert(coefficients->runtimeArrayScalarType == ShaderScalarType::F32);
  static_assert(coefficients->runtimeArrayLanes == 1);
  static_assert(
      shader.entryPoints.size() == 1 && shader.entryPoints.front().stage == ShaderStage::Compute,
      "The filter artifact requires exactly one compute entry");
  static_assert(shader.entryPoints.front().workgroupSize[2] == 1);
  static_assert(shader.matchesMember("params", "orderX", offsetof(ConvolveMatrixParams, orderX),
                                     sizeof(ConvolveMatrixParams::orderX), ShaderScalarType::I32));
  static_assert(shader.matchesMember("params", "orderY", offsetof(ConvolveMatrixParams, orderY),
                                     sizeof(ConvolveMatrixParams::orderY), ShaderScalarType::I32));
  static_assert(shader.matchesMember("params", "targetX", offsetof(ConvolveMatrixParams, targetX),
                                     sizeof(ConvolveMatrixParams::targetX), ShaderScalarType::I32));
  static_assert(shader.matchesMember("params", "targetY", offsetof(ConvolveMatrixParams, targetY),
                                     sizeof(ConvolveMatrixParams::targetY), ShaderScalarType::I32));
  static_assert(shader.matchesMember("params", "divisor", offsetof(ConvolveMatrixParams, divisor),
                                     sizeof(ConvolveMatrixParams::divisor), ShaderScalarType::F32));
  static_assert(shader.matchesMember("params", "bias", offsetof(ConvolveMatrixParams, bias),
                                     sizeof(ConvolveMatrixParams::bias), ShaderScalarType::F32));
  static_assert(shader.matchesMember("params", "edgeMode", offsetof(ConvolveMatrixParams, edgeMode),
                                     sizeof(ConvolveMatrixParams::edgeMode),
                                     ShaderScalarType::U32));
  static_assert(
      shader.matchesMember("params", "preserveAlpha", offsetof(ConvolveMatrixParams, preserveAlpha),
                           sizeof(ConvolveMatrixParams::preserveAlpha), ShaderScalarType::U32));
  static_assert(shader.matchesMember("params", "wrapLeft", offsetof(ConvolveMatrixParams, wrapLeft),
                                     sizeof(ConvolveMatrixParams::wrapLeft),
                                     ShaderScalarType::I32));
  static_assert(shader.matchesMember("params", "wrapTop", offsetof(ConvolveMatrixParams, wrapTop),
                                     sizeof(ConvolveMatrixParams::wrapTop), ShaderScalarType::I32));
  static_assert(
      shader.matchesMember("params", "wrapWidth", offsetof(ConvolveMatrixParams, wrapWidth),
                           sizeof(ConvolveMatrixParams::wrapWidth), ShaderScalarType::I32));
  static_assert(
      shader.matchesMember("params", "wrapHeight", offsetof(ConvolveMatrixParams, wrapHeight),
                           sizeof(ConvolveMatrixParams::wrapHeight), ShaderScalarType::I32));
  static_assert(shader.matchesMember(
      "params", "kernelUnitLengthX", offsetof(ConvolveMatrixParams, kernelUnitLengthX),
      sizeof(ConvolveMatrixParams::kernelUnitLengthX), ShaderScalarType::F32));
  static_assert(shader.matchesMember(
      "params", "kernelUnitLengthY", offsetof(ConvolveMatrixParams, kernelUnitLengthY),
      sizeof(ConvolveMatrixParams::kernelUnitLengthY), ShaderScalarType::F32));
  static_assert(shader.matchesMember("params", "pad0", offsetof(ConvolveMatrixParams, pad0),
                                     sizeof(ConvolveMatrixParams::pad0), ShaderScalarType::U32));
  static_assert(shader.matchesMember("params", "pad1", offsetof(ConvolveMatrixParams, pad1),
                                     sizeof(ConvolveMatrixParams::pad1), ShaderScalarType::U32));
  return true;
}

}  // namespace donner::gpu::shader::programs
