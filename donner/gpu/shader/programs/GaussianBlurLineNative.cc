#include "donner/gpu/shader/programs/GaussianBlur.h"
#include "donner/gpu/shader/programs/GaussianBlurArtifactValidation.h"
#include "donner/gpu/shader/programs/GaussianBlurLineSource.h"
#include "donner/gpu/shader/programs/GaussianBlurProjection.h"

namespace donner::gpu::shader::programs {
namespace {

#if !defined(__EMSCRIPTEN__) && (defined(__APPLE__) || defined(__linux__) || defined(_WIN32))
constexpr auto kGaussianBlurLineNativeArtifact =
    wgsl::Compile<kGaussianBlurLineSource, kGaussianBlurNativeProjection>();
constexpr CompiledShaderView kGaussianBlurLineNativeView = kGaussianBlurLineNativeArtifact.view();
static_assert(ValidateGaussianBlurArtifact<kGaussianBlurLineNativeView>());
#else
#error "GaussianBlurLineNativeShader is only built for a native backend"
#endif

}  // namespace

const CompiledShaderView& GaussianBlurLineNativeShader() {
  return kGaussianBlurLineNativeView;
}

}  // namespace donner::gpu::shader::programs
