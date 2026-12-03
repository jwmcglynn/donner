#pragma once
/// @file

#include <cstddef>
#include <map>
#include <string>
#include <vector>

#include "donner/base/Box.h"
#include "donner/editor/ImGuiIncludes.h"

namespace donner::editor {

/// Serialize the canvas controls submitted to the live ImGui draw list.
/// @param list Canvas draw list.
/// @param firstIndex First index belonging to the canvas controls.
/// @param crop Visible recording bounds.
/// @param icons Live texture IDs mapped to inline SVG icon definition IDs.
std::string CaptureSessionUiShapes(const ImDrawList& list, unsigned firstIndex, const Box2d& crop,
                                   const std::map<ImTextureID, std::string>& icons);

/// Reuses vector markup while the ImGui geometry, clip and icon bindings are identical.
class SessionUiShapeCache {
public:
  const std::string& capture(const ImDrawList& list, unsigned firstIndex, const Box2d& crop,
                             const std::map<ImTextureID, std::string>& icons) UTILS_LIFETIME_BOUND;

private:
  std::vector<std::byte> last_, next_;
  std::map<ImTextureID, std::string> icons_;
  std::string markup_;
};

}  // namespace donner::editor
