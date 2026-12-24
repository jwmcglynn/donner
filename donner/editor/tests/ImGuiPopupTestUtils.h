#pragma once
/// @file
/// Reads what ImGui drew into an open popup.

#include <gtest/gtest.h>

#include <algorithm>
#include <set>
#include <vector>

#include "donner/editor/ImGuiIncludes.h"
#include "donner/editor/ImGuiInternalIncludes.h"

namespace donner::editor::tests {

/// Rows of the open popup that are drawn as selected, counted from its last row. The rows from the
/// selected one on must be single lines of text. Fails the test if no popup is open.
inline std::vector<int> SelectedPopupRowsFromEnd() {
  const ImGuiContext& context = *ImGui::GetCurrentContext();
  if (context.OpenPopupStack.empty() || context.OpenPopupStack.back().Window == nullptr) {
    ADD_FAILURE() << "no popup is open";
    return {};
  }
  const ImGuiWindow& popup = *context.OpenPopupStack.back().Window;
  const ImU32 selectedColor = ImGui::GetColorU32(ImGuiCol_Header);
  std::set<int> rows;
  const ImVector<ImDrawVert>& vertices = popup.DrawList->VtxBuffer;
  for (int i = 0; i + 3 < vertices.Size; ++i) {
    // A row background is one quad, from its top left to its bottom right corner.
    if (std::all_of(&vertices[i], &vertices[i] + 4,
                    [&](const ImDrawVert& vertex) { return vertex.col == selectedColor; })) {
      const float top = vertices[i].pos.y;
      const float bottom = vertices[i + 2].pos.y;
      rows.insert(
          static_cast<int>((popup.DC.CursorMaxPos.y - (top + bottom) * 0.5f) / (bottom - top)));
      i += 3;
    }
  }
  return {rows.begin(), rows.end()};
}

}  // namespace donner::editor::tests
