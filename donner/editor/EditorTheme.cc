#include "donner/editor/EditorTheme.h"

namespace donner::editor {

namespace {

/// One accent's three tints (deepest to lightest).
struct AccentTints {
  ImU32 active;
  ImU32 defaultTint;
  ImU32 hover;
  css::RGBA defaultRgba;
};

AccentTints TintsFor(Accent accent) {
  switch (accent) {
    case Accent::AzimuthBlue:  // A: #3B79E0 / #4C8DF6 / #6BA0F8
      return {IM_COL32(0x3B, 0x79, 0xE0, 0xFF), IM_COL32(0x4C, 0x8D, 0xF6, 0xFF),
              IM_COL32(0x6B, 0xA0, 0xF8, 0xFF), css::RGBA(0x4C, 0x8D, 0xF6, 0xFF)};
    case Accent::SignalTeal:  // B: #249E8C / #31C6B3 / #54D9C8
      return {IM_COL32(0x24, 0x9E, 0x8C, 0xFF), IM_COL32(0x31, 0xC6, 0xB3, 0xFF),
              IM_COL32(0x54, 0xD9, 0xC8, 0xFF), css::RGBA(0x31, 0xC6, 0xB3, 0xFF)};
    case Accent::UltraViolet:  // C: #7B5CE6 / #9A7CF7 / #B29AF9
      return {IM_COL32(0x7B, 0x5C, 0xE6, 0xFF), IM_COL32(0x9A, 0x7C, 0xF7, 0xFF),
              IM_COL32(0xB2, 0x9A, 0xF9, 0xFF), css::RGBA(0x9A, 0x7C, 0xF7, 0xFF)};
  }
  // Unreachable for valid enum values; fall back to the shipped default.
  return {IM_COL32(0x24, 0x9E, 0x8C, 0xFF), IM_COL32(0x31, 0xC6, 0xB3, 0xFF),
          IM_COL32(0x54, 0xD9, 0xC8, 0xFF), css::RGBA(0x31, 0xC6, 0xB3, 0xFF)};
}

}  // namespace

EditorTheme EditorTheme::Dark(Accent accent) {
  EditorTheme t{};

  // Neutral graphite keeps the chrome quiet around colorful SVG artwork.
  t.surfaceCanvas = IM_COL32(0x11, 0x12, 0x15, 0xFF);
  t.surfaceSunken = IM_COL32(0x15, 0x16, 0x19, 0xFF);
  t.surfaceBase = IM_COL32(0x1B, 0x1D, 0x20, 0xFF);
  t.surfaceRaised = IM_COL32(0x24, 0x27, 0x2B, 0xFF);
  t.surfaceOverlay = IM_COL32(0x2B, 0x2F, 0x34, 0xFF);
  t.surfaceHover = IM_COL32(0x34, 0x39, 0x40, 0xFF);
  t.surfaceActive = IM_COL32(0x3C, 0x42, 0x4A, 0xFF);

  // Borders.
  t.borderSubtle = IM_COL32(0x30, 0x34, 0x3A, 0xFF);
  t.borderStrong = IM_COL32(0x46, 0x4C, 0x55, 0xFF);

  // Text.
  t.textPrimary = IM_COL32(0xF1, 0xF2, 0xF4, 0xFF);
  t.textMuted = IM_COL32(0xA8, 0xAD, 0xB5, 0xFF);
  t.textDisabled = IM_COL32(0x65, 0x6B, 0x74, 0xFF);

  // Accent (chosen variant) + dark ink.
  const AccentTints tints = TintsFor(accent);
  t.accentActive = tints.active;
  t.accentDefault = tints.defaultTint;
  t.accentHover = tints.hover;
  t.accentInk = IM_COL32(0x11, 0x12, 0x15, 0xFF);
  t.accentColor = tints.defaultRgba;

  // Selection is derived from the accent.
  t.selectionStroke = tints.defaultTint;
  t.isolationOutline =
      accent == Accent::UltraViolet ? IM_COL32(255, 186, 111, 255) : IM_COL32(178, 154, 249, 255);
  t.isolationScrim = IM_COL32(255, 255, 255, 60);
  t.selectionFillAlpha = 0.22f;

  // Semantic states.
  t.warning = IM_COL32(0xE3, 0xB3, 0x41, 0xFF);
  t.destructive = IM_COL32(0xF0, 0x61, 0x6A, 0xFF);
  t.success = IM_COL32(0x3F, 0xB9, 0x84, 0xFF);

  // Metrics keep their in-struct defaults (4 px grid, radii, control sizes).
  return t;
}

css::RGBA EditorTheme::selectionRgba(uint8_t alpha) const {
  return css::RGBA(accentColor.r, accentColor.g, accentColor.b, alpha);
}

void EditorTheme::applyToImGuiStyle(ImGuiStyle& style) const {
  const auto set = [&](ImGuiCol slot, ImU32 token) {
    style.Colors[slot] = ImGui::ColorConvertU32ToFloat4(token);
  };

  // Surfaces / containers.
  set(ImGuiCol_WindowBg, surfaceBase);
  set(ImGuiCol_ChildBg, surfaceBase);
  set(ImGuiCol_PopupBg, surfaceOverlay);
  set(ImGuiCol_MenuBarBg, surfaceRaised);
  set(ImGuiCol_TitleBg, surfaceRaised);
  set(ImGuiCol_TitleBgActive, surfaceRaised);
  set(ImGuiCol_TitleBgCollapsed, surfaceRaised);

  // Frames (fields, combos, checkboxes).
  set(ImGuiCol_FrameBg, surfaceRaised);
  set(ImGuiCol_FrameBgHovered, surfaceHover);
  set(ImGuiCol_FrameBgActive, surfaceActive);

  // Buttons.
  set(ImGuiCol_Button, surfaceRaised);
  set(ImGuiCol_ButtonHovered, surfaceHover);
  set(ImGuiCol_ButtonActive, surfaceActive);

  // Headers (tree rows, selectables, collapsing headers).
  set(ImGuiCol_Header, surfaceActive);
  set(ImGuiCol_HeaderHovered, surfaceHover);
  set(ImGuiCol_HeaderActive, surfaceActive);

  // Borders / separators.
  set(ImGuiCol_Border, borderSubtle);
  set(ImGuiCol_Separator, borderSubtle);
  set(ImGuiCol_SeparatorHovered, borderStrong);
  set(ImGuiCol_SeparatorActive, accentDefault);
  set(ImGuiCol_BorderShadow, IM_COL32(0, 0, 0, 0));

  // Text.
  set(ImGuiCol_Text, textPrimary);
  set(ImGuiCol_TextDisabled, textDisabled);

  // Accent-driven affordances.
  set(ImGuiCol_CheckMark, accentDefault);
  set(ImGuiCol_SliderGrab, accentDefault);
  set(ImGuiCol_SliderGrabActive, accentHover);
  set(ImGuiCol_NavHighlight, accentDefault);
  set(ImGuiCol_TextSelectedBg, WithAlpha(accentDefault, 88));
  set(ImGuiCol_DragDropTarget, accentHover);

  // Dock tabs read as a restrained panel header with one teal overline instead
  // of Dear ImGui's stock blue selected tab.
  set(ImGuiCol_Tab, surfaceRaised);
  set(ImGuiCol_TabHovered, surfaceHover);
  set(ImGuiCol_TabSelected, surfaceBase);
  set(ImGuiCol_TabSelectedOverline, accentDefault);
  set(ImGuiCol_TabDimmed, surfaceRaised);
  set(ImGuiCol_TabDimmedSelected, surfaceBase);
  set(ImGuiCol_TabDimmedSelectedOverline, borderStrong);
  set(ImGuiCol_DockingPreview, WithAlpha(accentDefault, 120));
  set(ImGuiCol_DockingEmptyBg, surfaceCanvas);

  // Tables and modal surfaces stay in the same graphite hierarchy.
  set(ImGuiCol_TableHeaderBg, surfaceRaised);
  set(ImGuiCol_TableBorderStrong, borderStrong);
  set(ImGuiCol_TableBorderLight, borderSubtle);
  set(ImGuiCol_TableRowBg, surfaceBase);
  set(ImGuiCol_TableRowBgAlt, WithAlpha(surfaceRaised, 110));
  set(ImGuiCol_ModalWindowDimBg, IM_COL32(0, 0, 0, 184));

  // Scrollbars.
  set(ImGuiCol_ScrollbarBg, surfaceSunken);
  set(ImGuiCol_ScrollbarGrab, surfaceHover);
  set(ImGuiCol_ScrollbarGrabHovered, surfaceActive);
  set(ImGuiCol_ScrollbarGrabActive, accentDefault);

  // Rounding.
  style.FrameRounding = radiusControl;
  style.GrabRounding = radiusControl;
  style.WindowRounding = radiusContainer;
  style.PopupRounding = radiusContainer;
  style.ChildRounding = radiusContainer;
  style.TabRounding = radiusControl;

  // Crisp professional-tool chrome: containers separate through hierarchy and
  // one-pixel rules, while editable fields retain a visible boundary.
  style.WindowBorderSize = 0.0f;
  style.ChildBorderSize = 0.0f;
  style.PopupBorderSize = 1.0f;
  style.FrameBorderSize = 1.0f;
  style.TabBorderSize = 0.0f;
  style.TabBarBorderSize = 1.0f;
  style.TabBarOverlineSize = 2.0f;
  style.DockingSeparatorSize = 1.0f;
  style.GrabMinSize = space3;

  // Padding / spacing (4 px grid).
  style.FramePadding = ImVec2(space2, space1);
  style.ItemSpacing = ImVec2(space2, 6.0f);
  style.WindowPadding = ImVec2(space2, space2);
  style.IndentSpacing = space4;
  style.ScrollbarSize = scrollbarSize;
  style.SeparatorTextBorderSize = 1.0f;
  style.SeparatorTextPadding = ImVec2(space1, space1);

  SetActive(*this);
}

const EditorTheme& EditorTheme::Active() {
  static EditorTheme active = EditorTheme::Dark(Accent::SignalTeal);
  return active;
}

void EditorTheme::SetActive(const EditorTheme& theme) {
  // Active() owns the single mutable instance; re-fetch and overwrite it.
  const_cast<EditorTheme&>(Active()) = theme;
}

ImU32 WithAlpha(ImU32 color, uint8_t alpha) {
  return (color & ~IM_COL32_A_MASK) | (static_cast<ImU32>(alpha) << IM_COL32_A_SHIFT);
}

}  // namespace donner::editor
