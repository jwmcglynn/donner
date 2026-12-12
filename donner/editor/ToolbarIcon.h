#pragma once
/// @file
///
/// Identity of every toolbar tool icon. Kept in a dependency-free header so the tool table can
/// name an icon without linking the icon rasterizer (`ToolbarIconSet`).

#include <array>
#include <cstdint>

namespace donner::editor {

/// A toolbar icon: the palette's tool buttons, in display order, then the paint type buttons of
/// the fill and stroke popup. Kept standalone so the registry-coverage test can iterate it without
/// a live ImGui context.
enum class ToolbarIcon : std::uint8_t {
  Select,        ///< Selection / black arrow tool.
  DirectSelect,  ///< X-ray Selection tool.
  Pen,           ///< Pen (path) tool.
  Text,          ///< Type / text tool.
  Eyedropper,    ///< Document pixel picker.
  Bone,          ///< Bone rigging tool.
  PaintNone,     ///< No paint.
  PaintSolid,    ///< Solid color paint.
  PaintLinear,   ///< Linear gradient paint.
  PaintRadial,   ///< Radial gradient paint.
  Rectangle,     ///< Rectangle shape tool.
  Ellipse,       ///< Ellipse shape tool.
  Line,          ///< Line shape tool.
};

/// Icons of the palette's tool buttons, in palette order. Each belongs to exactly one tool.
inline constexpr std::array<ToolbarIcon, 9> kToolIcons = {
    ToolbarIcon::Select,    ToolbarIcon::DirectSelect, ToolbarIcon::Pen,
    ToolbarIcon::Text,      ToolbarIcon::Eyedropper,   ToolbarIcon::Bone,
    ToolbarIcon::Rectangle, ToolbarIcon::Ellipse,      ToolbarIcon::Line,
};

/// Every toolbar icon. The single source of truth for the icon registry and its coverage test.
inline constexpr std::array<ToolbarIcon, 13> kToolbarIcons = {
    ToolbarIcon::Select,      ToolbarIcon::DirectSelect, ToolbarIcon::Pen,
    ToolbarIcon::Text,        ToolbarIcon::Eyedropper,   ToolbarIcon::Bone,
    ToolbarIcon::PaintNone,   ToolbarIcon::PaintSolid,   ToolbarIcon::PaintLinear,
    ToolbarIcon::PaintRadial, ToolbarIcon::Rectangle,    ToolbarIcon::Ellipse,
    ToolbarIcon::Line,
};

}  // namespace donner::editor
