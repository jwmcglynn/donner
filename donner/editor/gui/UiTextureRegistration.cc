#include "donner/editor/gui/UiTextureRegistration.h"

#include <cstdio>
#include <utility>

#include "donner/editor/gui/ImGuiRuntimeRenderer.h"
#include "donner/gpu/Device.h"
#include "donner/svg/renderer/RendererGeode.h"
#include "donner/svg/renderer/geode/GeodeDevice.h"

namespace donner::editor {

std::ostream& operator<<(std::ostream& os, UiTextureRegistrationStatus value) {
  switch (value) {
    case UiTextureRegistrationStatus::Accepted: return os << "Accepted";
    case UiTextureRegistrationStatus::Pending: return os << "Pending";
    case UiTextureRegistrationStatus::Refused: return os << "Refused";
  }
  return os << "UiTextureRegistrationStatus(" << static_cast<int>(value) << ")";
}

namespace {

/// The UI alpha interpretation matching \p alphaType.
/// @param alphaType Snapshot's alpha interpretation.
UiTextureAlphaMode UiAlphaModeOf(svg::AlphaType alphaType) {
  return alphaType == svg::AlphaType::Premultiplied ? UiTextureAlphaMode::Premultiplied
                                                    : UiTextureAlphaMode::Straight;
}

/// Registers \p view for \p dimensions, filling in \p backing's view on success.
/// @param renderer Installed UI renderer. @param view View to register.
/// @param dimensions Sampled extent in pixels. @param alphaMode Alpha interpretation.
/// @param backing Receives the view.
[[gnu::noinline]] ImTextureID Register(ImGuiRuntimeRenderer& renderer,
                                       gpu::Result<gpu::TextureView>&& view,
                                       const Vector2i& dimensions, UiTextureAlphaMode alphaMode,
                                       UiTextureBacking* backing) {
  if (view.hasError()) {
    return 0;
  }
  const gpu::Result<UiTextureId> registered =
      renderer.registry().registerTexture(UiTextureDescriptor{
          view.result(),
          {static_cast<uint32_t>(dimensions.x), static_cast<uint32_t>(dimensions.y)},
          alphaMode});
  if (registered.hasError()) {
    return 0;
  }
  backing->view = std::move(view).result();
  return registered.result().imTextureId();
}

UiTextureRegistrationResult TryRegisterImportedSnapshot(
    ImGuiRuntimeRenderer& renderer, const svg::RendererGeodeTextureSnapshot& snapshot,
    const Vector2i& dimensions, UiTextureAlphaMode alphaMode, UiTextureBacking& backing) {
  const gpu::TextureExport* exported = snapshot.textureExport();
  if (exported == nullptr) {
    return {};
  }
  if (!backing.texture.isValid()) {
    gpu::Result<gpu::Texture> imported = renderer.device().registerTexture(*exported);
    if (imported.hasError()) {
      return {};
    }
    backing.texture = std::move(imported).result();
  }
  switch (renderer.device().textureSourceStatus(backing.texture)) {
    case gpu::TextureSourceStatus::Pending: return {UiTextureRegistrationStatus::Pending, 0};
    case gpu::TextureSourceStatus::Failed:
      backing.texture = {};
      backing.view = {};
      return {};
    case gpu::TextureSourceStatus::Ready: break;
  }

  const ImTextureID texture =
      Register(renderer,
               renderer.device().createTextureView(backing.texture,
                                                   gpu::TextureViewDescriptor{"uiImported"}),
               dimensions, alphaMode, &backing);
  if (texture == 0) {
    backing.texture = {};
    backing.view = {};
    return {};
  }
  return {UiTextureRegistrationStatus::Accepted, texture};
}

ImTextureID RegisterOrderedImportedSnapshot(ImGuiRuntimeRenderer& renderer,
                                            const svg::RendererGeodeTextureSnapshot& snapshot,
                                            const Vector2i& dimensions,
                                            UiTextureAlphaMode alphaMode,
                                            UiTextureBacking& backing) {
  const gpu::TextureExport* exported = snapshot.textureExport();
  if (exported == nullptr) {
    return 0;
  }
  gpu::Result<gpu::Texture> imported = geode::RegisterOrderedTexture(renderer.device(), *exported);
  if (imported.hasError()) {
    return 0;
  }
  const ImTextureID texture =
      Register(renderer,
               renderer.device().createTextureView(imported.result(),
                                                   gpu::TextureViewDescriptor{"uiImported"}),
               dimensions, alphaMode, &backing);
  if (texture != 0) {
    backing.texture = std::move(imported).result();
  }
  return texture;
}

}  // namespace

bool HasUiTextureRegistry() {
  return CurrentUiTextureRegistry() != nullptr && CurrentImGuiRuntimeRenderer() != nullptr;
}

std::uint64_t CurrentUiTextureDeviceId() {
  const ImGuiRuntimeRenderer* renderer = CurrentImGuiRuntimeRenderer();
  return renderer != nullptr ? renderer->device().deviceId() : 0;
}

std::weak_ptr<const void> CurrentUiTextureRegistrationLifetime() {
  const ImGuiRuntimeRenderer* renderer = CurrentImGuiRuntimeRenderer();
  return renderer != nullptr ? renderer->retirementLifetime() : std::weak_ptr<const void>();
}

UiTextureRegistrationResult TryRegisterUiSnapshotTexture(
    const svg::RendererTextureSnapshot& snapshot, UiTextureBacking* backing,
    std::optional<UiTextureAlphaMode> alphaModeOverride) {
  ImGuiRuntimeRenderer* renderer = CurrentImGuiRuntimeRenderer();
  if (renderer == nullptr || backing == nullptr ||
      snapshot.backend() != svg::RendererTextureSnapshotBackend::Geode) {
    return {};
  }

  const auto& geodeSnapshot = static_cast<const svg::RendererGeodeTextureSnapshot&>(snapshot);
  const Vector2i dimensions = geodeSnapshot.dimensions();
  if (dimensions.x <= 0 || dimensions.y <= 0) {
    return {};
  }

  const gpu::Texture* runtimeTexture = geodeSnapshot.runtimeTexture();
  if (runtimeTexture == nullptr) {
    return {};
  }
  const UiTextureAlphaMode alphaMode =
      alphaModeOverride.value_or(UiAlphaModeOf(geodeSnapshot.alphaType()));
  if (runtimeTexture->deviceId() == renderer->device().deviceId()) {
    const ImTextureID texture =
        Register(*renderer,
                 renderer->device().createTextureView(*runtimeTexture,
                                                      gpu::TextureViewDescriptor{"uiSnapshot"}),
                 dimensions, alphaMode, backing);
    return {
        texture != 0 ? UiTextureRegistrationStatus::Accepted : UiTextureRegistrationStatus::Refused,
        texture};
  }

  // Rendered on a different device than the interface is drawn on, so it reaches the interface
  // only by being registered on the drawing device, from the export the snapshot took on its
  // producer's thread. This thread never touches the producing device, which another thread may be
  // rendering on; a snapshot that only borrows a frame target has no export and is refused.
  return TryRegisterImportedSnapshot(*renderer, geodeSnapshot, dimensions, alphaMode, *backing);
}

ImTextureID RegisterUiSnapshotTexture(const svg::RendererTextureSnapshot& snapshot,
                                      UiTextureBacking* backing,
                                      std::optional<UiTextureAlphaMode> alphaModeOverride) {
  ImGuiRuntimeRenderer* renderer = CurrentImGuiRuntimeRenderer();
  if (renderer == nullptr || backing == nullptr ||
      snapshot.backend() != svg::RendererTextureSnapshotBackend::Geode) {
    return 0;
  }

  const auto& geodeSnapshot = static_cast<const svg::RendererGeodeTextureSnapshot&>(snapshot);
  const Vector2i dimensions = geodeSnapshot.dimensions();
  const gpu::Texture* runtimeTexture = geodeSnapshot.runtimeTexture();
  if (dimensions.x <= 0 || dimensions.y <= 0 || runtimeTexture == nullptr) {
    return 0;
  }
  const UiTextureAlphaMode alphaMode =
      alphaModeOverride.value_or(UiAlphaModeOf(geodeSnapshot.alphaType()));
  if (runtimeTexture->deviceId() == renderer->device().deviceId()) {
    return Register(*renderer,
                    renderer->device().createTextureView(*runtimeTexture,
                                                         gpu::TextureViewDescriptor{"uiSnapshot"}),
                    dimensions, alphaMode, backing);
  }

  return RegisterOrderedImportedSnapshot(*renderer, geodeSnapshot, dimensions, alphaMode, *backing);
}

bool RetireUiTexture(ImTextureID texture, UiTextureBacking* backing) {
  ImGuiRuntimeRenderer* renderer = CurrentImGuiRuntimeRenderer();
  UiTextureRegistry* registry = CurrentUiTextureRegistry();
  if (texture == 0 || backing == nullptr || renderer == nullptr || registry == nullptr) {
    return false;
  }
  const UiTextureId id = UiTextureId::FromImTextureId(texture);
  const gpu::Status retired = registry->retire(id);
  if (retired.hasError()) {
    // The registry reports a double release; swallowing it would hide the producer bug it exists
    // to name.
    std::fprintf(stderr, "UI texture retire failed: %s\n", retired.error().toString().c_str());
    return false;
  }
  renderer->retainTextureBackingUntilReleased(id, std::move(backing->texture),
                                              std::move(backing->view));
  return true;
}

}  // namespace donner::editor
