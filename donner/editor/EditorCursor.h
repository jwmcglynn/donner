#pragma once
/// @file
///
/// Identity of every custom editor cursor. Kept in a dependency-free header so tools and the tool
/// table can name a cursor without linking the cursor rasterizer (`RotateCursorSet`).

#include <array>
#include <cstdint>

namespace donner::editor {

/// Every custom editor cursor, so the cursor set and its completeness /
/// snapshot tests share one enumeration. `Rotate` and `Scale` are oriented per
/// selection corner (see \ref donner::editor::CursorUsesCorner "CursorUsesCorner"); the rest ignore
/// the corner.
enum class EditorCursor : std::uint8_t {
  Select,
  DirectSelect,
  Pen,
  PenAdd,
  PenRemove,
  PenClose,
  Rotate,
  Scale,
  PathModify,
  PanOpen,
  PanClosed,
  Text,
  Crosshair,
};

/// Every editor cursor, in a stable order. Single source of truth for the
/// cursor-set completeness test.
inline constexpr std::array<EditorCursor, 13> kEditorCursors = {
    EditorCursor::DirectSelect, EditorCursor::Select,    EditorCursor::Pen,
    EditorCursor::PenAdd,       EditorCursor::PenRemove, EditorCursor::PenClose,
    EditorCursor::Rotate,       EditorCursor::Scale,     EditorCursor::PathModify,
    EditorCursor::PanOpen,      EditorCursor::PanClosed, EditorCursor::Text,
    EditorCursor::Crosshair,
};

}  // namespace donner::editor
