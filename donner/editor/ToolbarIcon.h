#pragma once
/// @file
///
/// Identity of every toolbar tool icon. Kept in a dependency-free header so the tool table can
/// name an icon without linking the icon rasterizer (`ToolbarIconSet`).

#include <array>
#include <cstdint>

namespace donner::editor {

/// A tool that has a toolbar icon. Mirrors the palette buttons in display
/// order; kept standalone so the registry-coverage test can iterate it without
/// a live ImGui context.
enum class ToolbarIcon : std::uint8_t {
  Select,        ///< Selection / black arrow tool.
  DirectSelect,  ///< X-ray Selection tool.
  Pen,           ///< Pen (path) tool.
  Text,          ///< Type / text tool.
  Eyedropper,    ///< Document pixel picker.
  Bone,          ///< Bone rigging tool.
  Rectangle,     ///< Rectangle shape tool.
  Ellipse,       ///< Ellipse shape tool.
  Line,          ///< Line shape tool.
};

/// Every toolbar icon, in palette order. The single source of truth for the
/// icon registry and its coverage test.
inline constexpr std::array<ToolbarIcon, 9> kToolbarIcons = {
    ToolbarIcon::Select,    ToolbarIcon::DirectSelect, ToolbarIcon::Pen,
    ToolbarIcon::Text,      ToolbarIcon::Eyedropper,   ToolbarIcon::Bone,
    ToolbarIcon::Rectangle, ToolbarIcon::Ellipse,      ToolbarIcon::Line,
};

}  // namespace donner::editor
