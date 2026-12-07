#pragma once
/// @file
/// Reflected Tile resource and host-layout checks.
#include <cstddef>

#include "donner/gpu/shader/programs/Tile.h"
namespace donner::gpu::shader::programs {
/// Verifies every resource role, the entry interface and the host layout.
/// @tparam shader Static compiled interface.
template <const CompiledShaderView& shader>
consteval bool ValidateTileArtifact() {
  static_assert(shader.resources.size() == 3);
  static_assert(shader.entryPoints.size() == 1);
  static_assert(shader.entryPoints[0].stage == ShaderStage::Compute);
  static_assert(shader.entryPoints[0].workgroupSize[2] == 1);
  static_assert(shader.resource("inputTexture") &&
                shader.resource("inputTexture")->type ==
                    BindingType::SampledTexture2dUnfilterableFloat);
  static_assert(shader.resource("outputTexture") &&
                shader.resource("outputTexture")->type == BindingType::WriteOnlyStorageTexture2d);
  static_assert(shader.resource("outputTexture")->storageFormat == TextureFormat::RGBA32Float);
  static_assert(shader.resource("params") &&
                shader.resource("params")->type == BindingType::UniformBuffer);
  static_assert(shader.resource("params")->minSizeBytes == sizeof(TileParams));
  static_assert(shader.resource("params")->alignmentBytes == alignof(TileParams));
  static_assert(shader.matchesMember("params", "srcX", offsetof(TileParams, srcX),
                                     sizeof(TileParams::srcX), ShaderScalarType::I32));
  static_assert(shader.matchesMember("params", "srcY", offsetof(TileParams, srcY),
                                     sizeof(TileParams::srcY), ShaderScalarType::I32));
  static_assert(shader.matchesMember("params", "srcW", offsetof(TileParams, srcW),
                                     sizeof(TileParams::srcW), ShaderScalarType::I32));
  static_assert(shader.matchesMember("params", "srcH", offsetof(TileParams, srcH),
                                     sizeof(TileParams::srcH), ShaderScalarType::I32));
  static_assert(shader.matchesMember("params", "invA", offsetof(TileParams, invA),
                                     sizeof(TileParams::invA), ShaderScalarType::F32));
  static_assert(shader.matchesMember("params", "invB", offsetof(TileParams, invB),
                                     sizeof(TileParams::invB), ShaderScalarType::F32));
  static_assert(shader.matchesMember("params", "invC", offsetof(TileParams, invC),
                                     sizeof(TileParams::invC), ShaderScalarType::F32));
  static_assert(shader.matchesMember("params", "invD", offsetof(TileParams, invD),
                                     sizeof(TileParams::invD), ShaderScalarType::F32));
  static_assert(shader.matchesMember("params", "invE", offsetof(TileParams, invE),
                                     sizeof(TileParams::invE), ShaderScalarType::F32));
  static_assert(shader.matchesMember("params", "invF", offsetof(TileParams, invF),
                                     sizeof(TileParams::invF), ShaderScalarType::F32));
  static_assert(shader.matchesMember("params", "stepXX", offsetof(TileParams, stepXX),
                                     sizeof(TileParams::stepXX), ShaderScalarType::F32));
  static_assert(shader.matchesMember("params", "stepXY", offsetof(TileParams, stepXY),
                                     sizeof(TileParams::stepXY), ShaderScalarType::F32));
  static_assert(shader.matchesMember("params", "stepYX", offsetof(TileParams, stepYX),
                                     sizeof(TileParams::stepYX), ShaderScalarType::F32));
  static_assert(shader.matchesMember("params", "stepYY", offsetof(TileParams, stepYY),
                                     sizeof(TileParams::stepYY), ShaderScalarType::F32));
  static_assert(shader.matchesMember("params", "userX0", offsetof(TileParams, userX0),
                                     sizeof(TileParams::userX0), ShaderScalarType::F32));
  static_assert(shader.matchesMember("params", "userY0", offsetof(TileParams, userY0),
                                     sizeof(TileParams::userY0), ShaderScalarType::F32));
  static_assert(shader.matchesMember("params", "userW", offsetof(TileParams, userW),
                                     sizeof(TileParams::userW), ShaderScalarType::F32));
  static_assert(shader.matchesMember("params", "userH", offsetof(TileParams, userH),
                                     sizeof(TileParams::userH), ShaderScalarType::F32));
  static_assert(shader.matchesMember("params", "transformed", offsetof(TileParams, transformed),
                                     sizeof(TileParams::transformed), ShaderScalarType::U32));
  static_assert(shader.matchesMember("params", "pad0", offsetof(TileParams, pad0),
                                     sizeof(TileParams::pad0), ShaderScalarType::U32));
  return true;
}
}  // namespace donner::gpu::shader::programs
