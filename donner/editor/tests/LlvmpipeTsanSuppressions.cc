/// @file
/// ThreadSanitizer suppressions scoped to the uninstrumented Mesa llvmpipe Vulkan driver.
///
/// On Linux CI without hardware GPUs, the headless Geode backend runs on Mesa llvmpipe
/// (`libvulkan_lvp.so`), an uninstrumented system Vulkan ICD that compiles shaders on worker
/// threads through system `libLLVM`. Their internal synchronization (such as `lp_fence_destroy`
/// in `libvulkan_lvp.so` and `llvm::StringMapImpl::LookupBucketFor` /
/// `llvm::ConstantDataSequential::getImpl` in `libLLVM`) is not instrumented, so ThreadSanitizer
/// observes data races between llvmpipe worker threads inside those libraries.
///
/// Using `race:` rules suppresses only data-race reports involving `libvulkan_lvp.so` and
/// `libLLVM` (version-agnostic prefix so it matches distro sonames like `libLLVM.so.21.1` and
/// `libLLVM-19.so.1`) while keeping mutex lock/unlock tracking intact.
/// `called_from_lib:libvulkan_lvp.so` cannot be used here because disabling interceptors across
/// the llvmpipe/`libLLVM` boundary drops mutex-unlock tracking and triggers false
/// `lock-order-inversion` reports in `llvm::MCJIT::setObjectCache` and
/// `llvm::MCJIT::RegisterJITEventListener`. Race detection remains enabled for Donner code and
/// for other libraries outside those driver stacks.
///
/// This target is linked with `alwayslink = True` because nothing references the symbol directly;
/// the sanitizer runtime provides a weak default that returns an empty list, and this strong
/// definition replaces it.

#if defined(__linux__) && !defined(__EMSCRIPTEN__)

/// Default ThreadSanitizer suppression list consulted by the sanitizer runtime at startup.
///
/// @return Newline-separated ThreadSanitizer suppression rules.
// NOLINTNEXTLINE(bugprone-reserved-identifier,cert-dcl37-c,cert-dcl51-cpp,readability-identifier-naming)
extern "C" const char* __tsan_default_suppressions() {
  return "race:libvulkan_lvp.so\n"
         "race:libLLVM\n";
}

#endif
