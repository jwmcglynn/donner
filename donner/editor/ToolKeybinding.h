#pragma once
/// @file
///
/// Display label and single-key shortcut of each editor tool, and the palette's primary tools,
/// as views of the tool table in `ToolDescriptor.h`. Pure header (no ImGui, no `EditorShell`), so
/// the toolbar tooltip text and the keyboard shortcut handler share one source of truth that is
/// unit-testable without a live ImGui/GL context.

#include <array>
#include <cstddef>
#include <string_view>

#include "donner/editor/ToolDescriptor.h"

namespace donner::editor {

/// Display label and single-key shortcut for a tool. `key` is the binding
/// design-tool users expect (Selection = V, Pen = P, Type = T); `label` is the tool's
/// human name. The toolbar renders the tooltip as `"<label> (<key>)"`.
struct ToolKeybinding {
  std::string_view label;  //!< User-visible shortcut label.
  char key = '\0';         //!< Single-character keyboard binding, or zero when none is assigned.
};

/// The tool each palette slot shows first, in palette order. Selection also hosts X-ray
/// Selection in its flyout.
inline constexpr std::array<ToolId, kToolbarSlotCount> kToolbarTools = [] {
  std::array<ToolId, kToolbarSlotCount> tools{};
  for (const ToolbarSlotDescriptor& slot : kToolbarSlots) {
    tools[static_cast<std::size_t>(slot.slot)] = PrimaryToolForSlot(slot.slot);
  }
  return tools;
}();

/// Map a tool to its display label and standard shortcut key.
[[nodiscard]] constexpr ToolKeybinding KeybindingForTool(ToolId tool) {
  const ToolDescriptor& descriptor = DescriptorForTool(tool);
  return ToolKeybinding{descriptor.displayName, descriptor.shortcut};
}

}  // namespace donner::editor
