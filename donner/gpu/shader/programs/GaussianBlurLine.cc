#include "donner/gpu/shader/programs/GaussianBlur.h"
#include "donner/gpu/shader/programs/GaussianBlurArtifactValidation.h"
#include "donner/gpu/shader/programs/GaussianBlurLineSource.h"
#include "donner/gpu/shader/programs/GaussianBlurProjection.h"

namespace donner::gpu::shader::programs {
namespace {

constexpr auto kGaussianBlurLineArtifact =
    wgsl::Compile<kGaussianBlurLineSource, kGaussianBlurGeodeProjection>();
constexpr CompiledShaderView kGaussianBlurLineView = kGaussianBlurLineArtifact.view();
static_assert(ValidateGaussianBlurArtifact<kGaussianBlurLineView>());

}  // namespace

const CompiledShaderView& GaussianBlurLineShader() {
  return kGaussianBlurLineView;
}

}  // namespace donner::gpu::shader::programs
