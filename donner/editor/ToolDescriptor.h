#pragma once
/// @file
///
/// The editor's tool table: one \ref donner::editor::ToolDescriptor per tool. The toolbar,
/// tooltips, single-key shortcuts, tool switching, session replays and the editor-control MCP
/// surface all read tool identity from this table, so a new tool is registered by adding its
/// `ToolId` and one descriptor row. The table is constexpr data with no ImGui dependency, so it
/// is unit-testable headlessly.

#include <array>
#include <cstddef>
#include <cstdint>
#include <optional>
#include <ostream>
#include <string_view>

#include "donner/base/Utils.h"
#include "donner/editor/EditorCursor.h"
#include "donner/editor/ToolbarIcon.h"

namespace donner::editor {

/// The editor's interactive tools. The only tool identity in the editor; every other tool
/// property is read from the tool's \ref ToolDescriptor.
enum class ToolId : std::uint8_t {
  Select,        ///< Group-aware selection tool.
  DirectSelect,  ///< Select individual shapes through groups.
  Pen,           ///< Pen (path) tool.
  Text,          ///< Type / Text tool.
  Eyedropper,    ///< Document pixel picker.
  Bone,          ///< Bone rigging tool.
  Rectangle,     ///< Rectangle shape tool.
  Ellipse,       ///< Ellipse and circle shape tool.
  Line,          ///< Line shape tool.
};

/// Number of \ref ToolId values.
inline constexpr std::size_t kToolCount = 9;

/// Ostream output operator for \ref ToolId, for test diagnostics.
inline std::ostream& operator<<(std::ostream& os, ToolId tool) {
  switch (tool) {
    case ToolId::Select: return os << "ToolId::Select";
    case ToolId::DirectSelect: return os << "ToolId::DirectSelect";
    case ToolId::Pen: return os << "ToolId::Pen";
    case ToolId::Text: return os << "ToolId::Text";
    case ToolId::Eyedropper: return os << "ToolId::Eyedropper";
    case ToolId::Bone: return os << "ToolId::Bone";
    case ToolId::Rectangle: return os << "ToolId::Rectangle";
    case ToolId::Ellipse: return os << "ToolId::Ellipse";
    case ToolId::Line: return os << "ToolId::Line";
  }
  UTILS_UNREACHABLE();
}

/// A button position in the canvas tool palette. Tools that share a slot form that slot's
/// flyout; the button shows the slot's most recently used tool.
enum class ToolbarSlot : std::uint8_t {
  Selection,   ///< Selection and X-ray Selection.
  Pen,         ///< Pen.
  Text,        ///< Type.
  Shape,       ///< Rectangle, Ellipse and Line.
  Eyedropper,  ///< Eyedropper.
  Bone,        ///< Bone.
};

/// Number of \ref ToolbarSlot values.
inline constexpr std::size_t kToolbarSlotCount = 6;

/// Ostream output operator for \ref ToolbarSlot, for test diagnostics.
inline std::ostream& operator<<(std::ostream& os, ToolbarSlot slot) {
  switch (slot) {
    case ToolbarSlot::Selection: return os << "ToolbarSlot::Selection";
    case ToolbarSlot::Pen: return os << "ToolbarSlot::Pen";
    case ToolbarSlot::Text: return os << "ToolbarSlot::Text";
    case ToolbarSlot::Shape: return os << "ToolbarSlot::Shape";
    case ToolbarSlot::Eyedropper: return os << "ToolbarSlot::Eyedropper";
    case ToolbarSlot::Bone: return os << "ToolbarSlot::Bone";
  }
  UTILS_UNREACHABLE();
}

/// One toolbar slot: its button and, when the slot holds more than one tool, its flyout.
struct ToolbarSlotDescriptor {
  ToolbarSlot slot;           //!< Slot identity; equals its index in \ref kToolbarSlots.
  std::string_view buttonId;  //!< ImGui id of the slot's palette button.
  /// ImGui popup id of the slot's flyout; empty when the slot holds a single tool.
  std::string_view flyoutPopup;
};

/// Everything the editor knows about one tool, apart from the `Tool` object that receives its
/// pointer events (bound by the shell, see `EditorShell::toolObject`).
struct ToolDescriptor {
  ToolId id;                     //!< Tool identity; equals its index in \ref kToolDescriptors.
  std::string_view displayName;  //!< User-visible name, used by tooltips and flyout rows.
  /// Single-key shortcut: an uppercase letter from A to Z, or one of the punctuation keys in
  /// \ref kToolShortcutPunctuation (the shell maps it to a key code).
  char shortcut;
  /// Stable name in session replays and the editor-control MCP surface, or empty when the tool
  /// is not exposed there. Saved replays store this string, so it never changes.
  std::string_view replayName;
  ToolbarIcon icon;  //!< Toolbar and flyout icon.
  /// Fixed cursor the shell shows over the canvas when no handle under the pointer calls for
  /// another one. Empty for tools whose cursor follows what a click would do (the pen) and for
  /// tools that keep the system cursor.
  std::optional<EditorCursor> defaultCursor;
  ToolbarSlot slot;  //!< Palette slot; tools sharing a slot form its flyout in table order.
  /// Usage hint appended to the tooltip, or empty.
  std::string_view tooltipHint;
};

/// Every tool, indexed by \ref ToolId.
inline constexpr std::array<ToolDescriptor, kToolCount> kToolDescriptors = {{
    {ToolId::Select, "Selection", 'V', "select", ToolbarIcon::Select, EditorCursor::Select,
     ToolbarSlot::Selection, " - Hold or click the corner for selection tools"},
    {ToolId::DirectSelect, "X-ray Selection", 'A', "", ToolbarIcon::DirectSelect,
     EditorCursor::DirectSelect, ToolbarSlot::Selection,
     " - Hold over artwork to pick an object underneath"},
    {ToolId::Pen, "Pen", 'P', "pen", ToolbarIcon::Pen, std::nullopt, ToolbarSlot::Pen, ""},
    {ToolId::Text, "Type", 'T', "text", ToolbarIcon::Text, EditorCursor::Text, ToolbarSlot::Text,
     ""},
    {ToolId::Eyedropper, "Eyedropper", 'I', "", ToolbarIcon::Eyedropper, std::nullopt,
     ToolbarSlot::Eyedropper, ""},
    {ToolId::Bone, "Bone", 'B', "", ToolbarIcon::Bone, std::nullopt, ToolbarSlot::Bone, ""},
    {ToolId::Rectangle, "Rectangle", 'M', "rectangle", ToolbarIcon::Rectangle, std::nullopt,
     ToolbarSlot::Shape, ""},
    {ToolId::Ellipse, "Ellipse", 'L', "ellipse", ToolbarIcon::Ellipse, std::nullopt,
     ToolbarSlot::Shape, ""},
    {ToolId::Line, "Line", '\\', "line", ToolbarIcon::Line, std::nullopt, ToolbarSlot::Shape, ""},
}};

/// Every palette slot, indexed by \ref ToolbarSlot, in left-to-right order.
inline constexpr std::array<ToolbarSlotDescriptor, kToolbarSlotCount> kToolbarSlots = {{
    {ToolbarSlot::Selection, "##select_tool", "Selection tools"},
    {ToolbarSlot::Pen, "##pen_tool", ""},
    {ToolbarSlot::Text, "##text_tool", ""},
    {ToolbarSlot::Shape, "##shape_tool", "Shape tools"},
    {ToolbarSlot::Eyedropper, "##eyedropper_tool", ""},
    {ToolbarSlot::Bone, "##bone_tool", ""},
}};

/// Whether every row of both tables sits at the index of its own identity, which the lookup
/// functions below rely on.
[[nodiscard]] constexpr bool ToolTablesAreIndexedByIdentity() {
  for (std::size_t i = 0; i < kToolDescriptors.size(); ++i) {
    if (static_cast<std::size_t>(kToolDescriptors[i].id) != i) {
      return false;
    }
  }
  for (std::size_t i = 0; i < kToolbarSlots.size(); ++i) {
    if (static_cast<std::size_t>(kToolbarSlots[i].slot) != i) {
      return false;
    }
  }
  return true;
}
static_assert(ToolTablesAreIndexedByIdentity(), "tool table rows must be in identity order");

/// Punctuation keys a tool may use as its shortcut, besides the letters A to Z.
inline constexpr std::string_view kToolShortcutPunctuation = "\\";

/// Whether @p shortcut is a key the shell can map: an uppercase letter or a key in
/// \ref kToolShortcutPunctuation.
[[nodiscard]] constexpr bool IsSupportedToolShortcut(char shortcut) {
  return (shortcut >= 'A' && shortcut <= 'Z') ||
         kToolShortcutPunctuation.find(shortcut) != std::string_view::npos;
}

/// Whether every shortcut is a supported key and no two tools share one.
[[nodiscard]] constexpr bool ToolShortcutsAreUniqueKeys() {
  for (std::size_t i = 0; i < kToolDescriptors.size(); ++i) {
    const char shortcut = kToolDescriptors[i].shortcut;
    if (!IsSupportedToolShortcut(shortcut)) {
      return false;
    }
    for (std::size_t j = i + 1; j < kToolDescriptors.size(); ++j) {
      if (kToolDescriptors[j].shortcut == shortcut) {
        return false;
      }
    }
  }
  return true;
}
static_assert(ToolShortcutsAreUniqueKeys(),
              "tool shortcuts must be unique letters A to Z or supported punctuation keys");

/// The descriptor for @p id.
[[nodiscard]] constexpr const ToolDescriptor& DescriptorForTool(ToolId id) {
  return kToolDescriptors[static_cast<std::size_t>(id)];
}

/// The descriptor for @p slot.
[[nodiscard]] constexpr const ToolbarSlotDescriptor& DescriptorForSlot(ToolbarSlot slot) {
  return kToolbarSlots[static_cast<std::size_t>(slot)];
}

/// The tool whose \ref ToolDescriptor::replayName is @p name, or nullopt when none is.
[[nodiscard]] constexpr std::optional<ToolId> ToolIdForReplayName(std::string_view name) {
  if (name.empty()) {
    return std::nullopt;
  }
  for (const ToolDescriptor& descriptor : kToolDescriptors) {
    if (descriptor.replayName == name) {
      return descriptor.id;
    }
  }
  return std::nullopt;
}

/// Number of tools in @p slot.
[[nodiscard]] constexpr std::size_t ToolCountInSlot(ToolbarSlot slot) {
  std::size_t count = 0;
  for (const ToolDescriptor& descriptor : kToolDescriptors) {
    count += descriptor.slot == slot ? 1u : 0u;
  }
  return count;
}

/// Whether @p slot shows a flyout, which it does when it holds more than one tool.
[[nodiscard]] constexpr bool SlotHasFlyout(ToolbarSlot slot) {
  return ToolCountInSlot(slot) > 1;
}

/// Whether exactly the slots that hold several tools name a flyout popup.
[[nodiscard]] constexpr bool FlyoutPopupsMatchSlotMembership() {
  for (const ToolbarSlotDescriptor& slot : kToolbarSlots) {
    if (SlotHasFlyout(slot.slot) == slot.flyoutPopup.empty()) {
      return false;
    }
  }
  return true;
}
static_assert(FlyoutPopupsMatchSlotMembership(),
              "a slot has a flyout popup id exactly when it holds several tools");

/// The first tool of @p slot in table order: the tool the slot shows until another of its tools
/// is used.
[[nodiscard]] constexpr ToolId PrimaryToolForSlot(ToolbarSlot slot) {
  for (const ToolDescriptor& descriptor : kToolDescriptors) {
    if (descriptor.slot == slot) {
      return descriptor.id;
    }
  }
  return ToolId::Select;
}

/// The tool each palette slot shows first, indexed by \ref ToolbarSlot.
inline constexpr std::array<ToolId, kToolbarSlotCount> kToolbarTools = [] {
  std::array<ToolId, kToolbarSlotCount> tools{};
  for (const ToolbarSlotDescriptor& slot : kToolbarSlots) {
    tools[static_cast<std::size_t>(slot.slot)] = PrimaryToolForSlot(slot.slot);
  }
  return tools;
}();

/// Number of tools that have a \ref ToolDescriptor::replayName.
[[nodiscard]] constexpr std::size_t ReplayToolCount() {
  std::size_t count = 0;
  for (const ToolDescriptor& descriptor : kToolDescriptors) {
    count += descriptor.replayName.empty() ? 0u : 1u;
  }
  return count;
}

/// Replay names of every tool exposed to session replays and the editor-control MCP surface, in
/// table order.
[[nodiscard]] constexpr std::array<std::string_view, ReplayToolCount()> ReplayToolNames() {
  std::array<std::string_view, ReplayToolCount()> names{};
  std::size_t next = 0;
  for (const ToolDescriptor& descriptor : kToolDescriptors) {
    if (!descriptor.replayName.empty()) {
      names[next++] = descriptor.replayName;
    }
  }
  return names;
}

}  // namespace donner::editor
