#include "donner/svg/renderer/geode/GeodeNativeRoot.h"

#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <format>
#include <memory>
#include <optional>
#include <ostream>
#include <string>
#include <string_view>
#include <utility>

#include "donner/base/StringUtils.h"
#include "donner/base/Utils.h"
#include "donner/gpu/GpuLimits.h"
#include "donner/svg/renderer/geode/GeodeRuntimeDeviceSource.h"
#if defined(__APPLE__)
#include "donner/gpu/metal/MetalDevice.h"
#endif
#if defined(__linux__)
#include "donner/gpu/vulkan/VulkanDevice.h"
#endif

namespace donner::geode {

namespace {

std::string_view ProcessBackendRequest() {
  const char* value = std::getenv("DONNER_GPU_BACKEND");
  return value != nullptr ? std::string_view(value) : std::string_view();
}

/// The native backend this platform's unconstrained roots select, or none on a platform without a
/// native backend.
std::optional<GpuBackendKind> PlatformDefaultGpuBackendKind() {
#if defined(__APPLE__)
  return GpuBackendKind::NativeMetal;
#elif defined(__linux__)
  return GpuBackendKind::NativeVulkan;
#else
  return std::nullopt;
#endif
}

/// Why a selection that names no backend has none on this platform. Typed as unsupported so
/// \ref SelectGpuRoot can refuse it without halting: nothing asked for a backend it failed to
/// serve.
gpu::GpuError NoPlatformDefaultBackend() {
  return gpu::GpuError{gpu::GpuErrorType::Unsupported, "this platform has no native GPU backend"};
}

enum class BackendRequestSource : uint8_t { Caller, Environment, Default };

struct ResolvedBackend {
  GpuBackendKind kind;
  BackendRequestSource source;
};

gpu::Result<GpuBackendKind> ParseBackendRequest(std::string_view request) {
  if (request.empty()) {
    if (const std::optional<GpuBackendKind> platformDefault = PlatformDefaultGpuBackendKind()) {
      return *platformDefault;
    }
    return NoPlatformDefaultBackend();
  }
  using namespace std::string_view_literals;
  if (StringUtils::EqualsLowercase(request, "metal"sv)) {
    return GpuBackendKind::NativeMetal;
  }
  if (StringUtils::EqualsLowercase(request, "vulkan"sv)) {
    return GpuBackendKind::NativeVulkan;
  }
  return gpu::GpuError{gpu::GpuErrorType::InvalidDescriptor,
                       std::format("DONNER_GPU_BACKEND={} names no GPU backend; accepted values: "
                                   "metal, vulkan",
                                   request)};
}

gpu::Result<ResolvedBackend> ResolveBackend(const GpuRootSelection& options,
                                            std::string_view request) {
  std::optional<ResolvedBackend> named;
  if (options.backend.has_value()) {
    named = ResolvedBackend{*options.backend, BackendRequestSource::Caller};
  } else if (!request.empty()) {
    gpu::Result<GpuBackendKind> requested = ParseBackendRequest(request);
    if (requested.hasError()) {
      return std::move(requested).error();
    }
    named = ResolvedBackend{requested.result(), BackendRequestSource::Environment};
  } else if (const std::optional<GpuBackendKind> platformDefault =
                 PlatformDefaultGpuBackendKind()) {
    named = ResolvedBackend{*platformDefault, BackendRequestSource::Default};
  }
  if (!named.has_value()) {
    return NoPlatformDefaultBackend();
  }
  const ResolvedBackend resolved = *named;
  if (resolved.kind == GpuBackendKind::External) {
    return gpu::GpuError{gpu::GpuErrorType::Unsupported,
                         "the external backend is adopted from a runtime device source, never "
                         "selected"};
  }
  if (options.requireVulkanPresentation && resolved.kind != GpuBackendKind::NativeVulkan) {
    return gpu::GpuError{gpu::GpuErrorType::InvalidDescriptor,
                         std::format("Vulkan presentation requested, but the {} backend resolved",
                                     GpuBackendKindName(resolved.kind))};
  }
  if (!options.requireVulkanPresentation && !options.requiredVulkanInstanceExtensions.empty()) {
    return gpu::GpuError{gpu::GpuErrorType::InvalidDescriptor,
                         "Vulkan instance extensions require presentation"};
  }
  return resolved;
}

[[noreturn]] void HaltOnUnservableBackendRequest(const std::string& reason) {
  std::fprintf(stderr, "[Geode] %s\n", reason.c_str());
  std::abort();
}

void ReportSelectedBackendOnce(GpuBackendKind kind, BackendRequestSource source,
                               std::string_view request) {
  if (source == BackendRequestSource::Default) {
    return;
  }
  constexpr uint32_t kSourceCount = static_cast<uint32_t>(BackendRequestSource::Default) + 1;
  static std::atomic<uint32_t> reported{0};
  const uint32_t pair =
      1u << (static_cast<uint32_t>(kind) * kSourceCount + static_cast<uint32_t>(source));
  if ((reported.fetch_or(pair, std::memory_order_relaxed) & pair) != 0) {
    return;
  }
  const std::string_view name = GpuBackendKindName(kind);
  switch (source) {
    case BackendRequestSource::Caller:
      std::fprintf(stderr, "[Geode] GPU backend: %.*s, named by the caller.\n",
                   static_cast<int>(name.size()), name.data());
      break;
    case BackendRequestSource::Environment:
      std::fprintf(stderr, "[Geode] GPU backend: %.*s, requested by DONNER_GPU_BACKEND=%.*s.\n",
                   static_cast<int>(name.size()), name.data(), static_cast<int>(request.size()),
                   request.data());
      break;
    case BackendRequestSource::Default: break;
  }
}

std::shared_ptr<GeodeGpuRoot> SelectNativeMetalRoot(
    const GpuRootSelection& options, std::shared_ptr<gpu::DeviceLostState> lostState) {
#if defined(__APPLE__)
  (void)options;
  const auto metal = gpu::metal::MetalDevice::QuerySystemCapabilities();
  if (!metal.has_value()) {
    std::fprintf(stderr, "[Geode/metal] No Metal device available.\n");
    return nullptr;
  }
  GeodeGpuRootCapabilities capabilities;
  capabilities.backend = GpuBackendKind::NativeMetal;
  capabilities.maxTextureDimension2D = metal->maxTextureDimension2D;
  capabilities.backendHint = GpuBackendHint::NonVulkan;
  return std::make_shared<GeodeGpuRoot>(capabilities, std::move(lostState));
#else
  (void)options;
  (void)lostState;
  std::fprintf(stderr, "[Geode] No native Metal backend on this platform.\n");
  return nullptr;
#endif
}

std::shared_ptr<GeodeGpuRoot> SelectNativeVulkanRoot(
    const GpuRootSelection& options, std::shared_ptr<gpu::DeviceLostState> lostState) {
#if defined(__linux__)
  if (!options.requireVulkanPresentation && !options.requiredVulkanInstanceExtensions.empty()) {
    std::fprintf(stderr, "[Geode/vulkan] Surface extensions need a presentation root.\n");
    return nullptr;
  }
  std::shared_ptr<gpu::vulkan::VulkanSharedRoot> nativeRoot =
      options.requireVulkanPresentation
          ? gpu::vulkan::VulkanDevice::CreateSharedRootWithPresentationSupport(
                options.requiredVulkanInstanceExtensions, lostState)
          : gpu::vulkan::VulkanDevice::CreateSharedRoot(lostState);
  if (nativeRoot == nullptr) {
    std::fprintf(stderr, "[Geode/vulkan] No Vulkan device available.\n");
    return nullptr;
  }
  return AdoptNativeVulkanRoot(std::move(nativeRoot), std::move(lostState));
#else
  (void)options;
  (void)lostState;
  std::fprintf(stderr, "[Geode] No native Vulkan backend on this platform.\n");
  return nullptr;
#endif
}

}  // namespace

GeodeGpuRoot::GeodeGpuRoot(GeodeGpuRootCapabilities capabilities,
                           std::shared_ptr<gpu::DeviceLostState> lostState,
                           std::shared_ptr<gpu::vulkan::VulkanSharedRoot> vulkanRoot)
    : capabilities_(capabilities),
      lostState_(std::move(lostState)),
      vulkanRoot_(std::move(vulkanRoot)) {
  UTILS_RELEASE_ASSERT(lostState_ != nullptr);
  UTILS_RELEASE_ASSERT_MSG(capabilities_.backend != GpuBackendKind::External,
                           "an external root is built only by AdoptRuntimeDeviceSource");
}

GeodeGpuRoot::GeodeGpuRoot(GeodeGpuRootCapabilities capabilities,
                           std::shared_ptr<gpu::DeviceLostState> lostState,
                           std::shared_ptr<GeodeRuntimeDeviceSource> deviceSource)
    : capabilities_(capabilities),
      lostState_(std::move(lostState)),
      deviceSource_(std::move(deviceSource)) {
  UTILS_RELEASE_ASSERT(lostState_ != nullptr && deviceSource_ != nullptr);
  capabilities_.backend = GpuBackendKind::External;
  if (capabilities_.isVulkan) {
    capabilities_.backendHint = GpuBackendHint::Vulkan;
  } else if (capabilities_.backendHint == GpuBackendHint::Vulkan) {
    capabilities_.isVulkan = true;
  }
}

bool GeodeGpuRoot::hasBackendDevice() const {
  if (capabilities_.backend == GpuBackendKind::NativeVulkan) {
    return vulkanRoot_ != nullptr;
  }
  if (capabilities_.backend == GpuBackendKind::External) {
    return deviceSource_ != nullptr;
  }
  return capabilities_.backend == GpuBackendKind::NativeMetal;
}

std::string_view GpuBackendKindName(GpuBackendKind kind) {
  switch (kind) {
    case GpuBackendKind::NativeMetal: return "native Metal";
    case GpuBackendKind::NativeVulkan: return "native Vulkan";
    case GpuBackendKind::Browser: return "browser";
    case GpuBackendKind::External: return "external runtime device";
  }
  UTILS_UNREACHABLE();
}

std::ostream& operator<<(std::ostream& os, GpuBackendKind kind) {
  return os << GpuBackendKindName(kind);
}

std::string_view GpuBackendHintName(GpuBackendHint hint) {
  switch (hint) {
    case GpuBackendHint::Unknown: return "unknown";
    case GpuBackendHint::Vulkan: return "Vulkan";
    case GpuBackendHint::NonVulkan: return "non-Vulkan";
  }
  UTILS_UNREACHABLE();
}

std::ostream& operator<<(std::ostream& os, GpuBackendHint hint) {
  return os << GpuBackendHintName(hint);
}

gpu::Result<GpuBackendKind> ProcessDefaultGpuBackendKind() {
  return ParseBackendRequest(ProcessBackendRequest());
}

gpu::Result<GpuBackendKind> ResolveGpuBackendKind(const GpuRootSelection& options,
                                                  std::string_view request) {
  gpu::Result<ResolvedBackend> resolved = ResolveBackend(options, request);
  if (resolved.hasError()) {
    return std::move(resolved).error();
  }
  return resolved.result().kind;
}

std::shared_ptr<GeodeGpuRoot> SelectGpuRoot(const GpuRootSelection& options) {
  const std::string_view request = ProcessBackendRequest();
  gpu::Result<ResolvedBackend> resolved = ResolveBackend(options, request);
  if (resolved.hasError()) {
    if (resolved.error().type == gpu::GpuErrorType::Unsupported) {
      std::fprintf(stderr, "[Geode] %s.\n", resolved.error().message.c_str());
      return nullptr;
    }
    HaltOnUnservableBackendRequest(resolved.error().message);
  }
  const GpuBackendKind kind = resolved.result().kind;
  const BackendRequestSource source = resolved.result().source;
  if (kind == GpuBackendKind::Browser) {
    if (source == BackendRequestSource::Environment) {
      HaltOnUnservableBackendRequest(
          std::format("DONNER_GPU_BACKEND={} is unavailable in this native build", request));
    }
    std::fprintf(stderr, "[Geode] Requested backend is unavailable in this native build.\n");
    return nullptr;
  }
  auto lostState = std::make_shared<gpu::DeviceLostState>();
  std::shared_ptr<GeodeGpuRoot> root = kind == GpuBackendKind::NativeMetal
                                           ? SelectNativeMetalRoot(options, std::move(lostState))
                                           : SelectNativeVulkanRoot(options, std::move(lostState));
  if (root == nullptr) {
    if (source == BackendRequestSource::Environment) {
      HaltOnUnservableBackendRequest(
          std::format("DONNER_GPU_BACKEND={} asked for the {} backend, which this process could "
                      "not select",
                      request, GpuBackendKindName(kind)));
    }
    return nullptr;
  }
  ReportSelectedBackendOnce(kind, source, request);
  return root;
}

std::shared_ptr<GeodeGpuRoot> AdoptNativeVulkanRoot(
    std::shared_ptr<gpu::vulkan::VulkanSharedRoot> nativeRoot,
    std::shared_ptr<gpu::DeviceLostState> lostState) {
#if defined(__linux__)
  if (nativeRoot == nullptr || lostState == nullptr || nativeRoot->lostState() != lostState) {
    return nullptr;
  }
  GeodeGpuRootCapabilities capabilities;
  capabilities.backend = GpuBackendKind::NativeVulkan;
  capabilities.maxTextureDimension2D = nativeRoot->maxTextureDimension2D();
  capabilities.isVulkan = true;
  capabilities.backendHint = GpuBackendHint::Vulkan;
  return std::make_shared<GeodeGpuRoot>(capabilities, std::move(lostState), std::move(nativeRoot));
#else
  (void)nativeRoot;
  (void)lostState;
  return nullptr;
#endif
}

std::shared_ptr<GeodeGpuRoot> AdoptRuntimeDeviceSource(
    std::shared_ptr<GeodeRuntimeDeviceSource> source, const GeodeGpuRootCapabilities& capabilities,
    std::shared_ptr<gpu::DeviceLostState> lostState) {
  if (source == nullptr || lostState == nullptr) {
    return nullptr;
  }
  return std::shared_ptr<GeodeGpuRoot>(
      new GeodeGpuRoot(capabilities, std::move(lostState), std::move(source)));
}

GeodeRuntimeDevice CreateGpuDeviceOver(std::shared_ptr<GeodeGpuRoot> root) {
  UTILS_RELEASE_ASSERT(root != nullptr);
  if (root->capabilities().backend == GpuBackendKind::External) {
    return {.device = root->deviceSource_->openRuntimeDevice()};
  }
  if (root->capabilities().backend == GpuBackendKind::NativeMetal) {
#if defined(__APPLE__)
    return {.device = gpu::metal::MetalDevice::Create(
                gpu::metal::MetalDevice::MemoryModel::Detected, gpu::kMaxBufferByteSize,
                std::chrono::seconds(5), root->lostState())};
#endif
  }
  if (root->capabilities().backend == GpuBackendKind::NativeVulkan) {
#if defined(__linux__)
    return {.device = gpu::vulkan::VulkanDevice::CreateOverSharedRoot(root->vulkanRoot())};
#endif
  }
  return {};
}

}  // namespace donner::geode
