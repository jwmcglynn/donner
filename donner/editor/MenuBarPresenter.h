#pragma once
/// @file

#include <cstdint>

#include "donner/editor/CompositedRenderingMode.h"

struct ImFont;

namespace donner::editor {

/// Display mode for the render-pane performance overlay, selected via the
/// View menu's "Performance Overlay" submenu.
enum class PerfOverlayMode : std::uint8_t {
  /// No performance UI is drawn over the render pane.
  Off,
  /// Compact rounded chip showing only smoothed FPS and frame ms.
  FpsPill,
  /// Full stacked frame-cost graph plus the presentation-memory graph.
  FullGraph,
};

/// Availability, focus, and toggle state sampled before drawing the application menus.
struct MenuBarState {
  /// Whether the XML source pane owns keyboard editing commands.
  bool sourcePaneFocused = false;
  /// An in-canvas text session owns editing shortcuts.
  bool textToolEditing = false;
  /// A non-source ImGui text field owns editing shortcuts.
  bool inspectorTextInputFocused = false;
  /// Whether the current document can be saved.
  bool canSave = false;
  /// Whether the recording toolbar can be opened.
  bool canOpenSessionRecording = false;
  /// Whether the current document can be restored from its saved source.
  bool canRevert = false;
  /// Whether the active editing context has an undo entry.
  bool canUndo = false;
  /// Whether the active editing context has a redo entry.
  bool canRedo = false;
  /// Whether source-focused editing mode is enabled.
  bool sourceFocusMode = true;
  /// True when the canvas has one or more selected shapes. Enables shape
  /// Cut/Copy when the source pane is not focused.
  bool hasShapeSelection = false;
  /// True when the shape clipboard holds a paste-able payload. Enables shape
  /// Paste / Paste in Front when the source pane is not focused.
  bool hasShapeClipboard = false;
  /// True when the canvas selection is exactly one or more `<text>` elements,
  /// the precondition for "Convert Text to Outlines".
  bool hasTextSelection = false;
  /// Whether the current selection can be grouped.
  bool canGroup = false;
  /// Whether the current selection can be ungrouped.
  bool canUngroup = false;
  /// True when the document has at least one selectable element. Enables the canvas "Select All"
  /// when the source pane is not focused.
  bool hasSelectableElements = false;
  /// Whether the bottom motion timeline panel can be toggled in the current workspace state.
  bool canToggleTimeline = false;
  /// Whether the bottom motion timeline panel is currently open.
  bool timelineOpen = false;
  /// Current visibility of the Compositor Debug Info panel (drives the View-menu
  /// checkmark). Off by default.
  bool showCompositorDebugPanel = false;
  /// Whether compositor tile boundaries and identities are drawn directly over the canvas.
  bool compositorTileOverlay = false;
  /// Whether the Geode geometry debug overlay (dynamically-dilated
  /// post-vertex Slug quad-triangle edges) is enabled on the document renderer
  /// (drives the View-menu checkmark). Off by default.
  bool geometryDebugOverlay = false;
  /// Current render-pane performance overlay mode (drives the View-menu
  /// checkmarks). Off by default.
  PerfOverlayMode perfOverlayMode = PerfOverlayMode::Off;
  /// Current composited rendering mode (drives the View-menu radio marks).
  /// Full compositing by default.
  CompositedRenderingMode compositedRenderingMode = CompositedRenderingMode::On;
  /// Whether the dockable panel layout is locked (drives the View-menu "Lock
  /// Panel Layout" checkmark). Locked by default.
  bool panelLayoutLocked = true;
};

/// Edge-triggered commands selected during one menu presentation pass.
struct MenuBarActions {
  /// Request the About dialog.
  bool openAbout = false;
  /// Request a new document.
  bool newFile = false;
  /// Request the file-open dialog.
  bool openFile = false;
  /// Request the sample picker.
  bool openSamples = false;
  /// Request saving the current document.
  bool saveFile = false;
  /// Request saving the document to a new path.
  bool saveFileAs = false;
  /// Request an SVG export of the visible viewport.
  bool exportViewportSvg = false;
  /// Request a viewport SVG export including selection overlays.
  bool exportViewportSvgWithOverlay = false;
  /// Open the floating recording toolbar.
  bool openSessionRecording = false;
  /// Request restoring the last saved document.
  bool revertFile = false;
  /// Request application shutdown.
  bool quit = false;
  /// Request undo in the active editing context.
  bool undo = false;
  /// Request redo in the active editing context.
  bool redo = false;
  /// Request cutting the active source or shape selection.
  bool cut = false;
  /// Request copying the active source or shape selection.
  bool copy = false;
  /// Request pasting into the active editing context.
  bool paste = false;
  /// Request pasting shapes without a positional offset.
  bool pasteInFront = false;
  /// Request converting selected text to paths.
  bool convertTextToOutlines = false;
  /// Request grouping the selected shapes.
  bool group = false;
  /// Request ungrouping the selected groups.
  bool ungroup = false;
  /// Text Select-All in the source/XML pane (fires when the source pane owns keyboard focus).
  bool selectAll = false;
  /// Canvas Select-All - selects every selectable element (fires when the source pane is not
  /// focused).
  bool selectAllCanvas = false;
  /// Text Deselect in the source/XML pane - collapses the text selection to the caret (fires when
  /// the source pane owns keyboard focus).
  bool deselectAll = false;
  /// Canvas Deselect-All - clears the canvas selection (fires when the source pane is not focused).
  bool deselectAllCanvas = false;
  /// Request increasing the viewport zoom.
  bool zoomIn = false;
  /// Request decreasing the viewport zoom.
  bool zoomOut = false;
  /// Request fitting the whole document into the canvas.
  bool zoomToFit = false;
  /// Request a one-to-one viewport zoom.
  bool actualSize = false;
  /// Request increasing the source editor font size.
  bool increaseSourceFontSize = false;
  /// Request decreasing the source editor font size.
  bool decreaseSourceFontSize = false;
  /// Request restoring the source editor font size to 100%.
  bool resetSourceFontSize = false;
  /// Request toggling source-focused editing mode.
  bool toggleSourceFocusMode = false;
  /// Request toggling the bottom motion timeline panel via the Window menu.
  bool toggleTimeline = false;
  /// Set when the user toggles the Compositor Debug Info panel via the View menu.
  bool toggleCompositorDebugPanel = false;
  /// Set when the user toggles compositor tile boundaries over the canvas.
  bool toggleCompositorTileOverlay = false;
  /// Set when the user toggles the Geode geometry debug overlay via the
  /// View menu.
  bool toggleGeometryDebugOverlay = false;
  /// Set when the user picks a performance overlay mode via the View menu.
  bool setPerfOverlayMode = false;
  /// Requested performance overlay mode; meaningful only while
  /// `setPerfOverlayMode` is true.
  PerfOverlayMode perfOverlayMode = PerfOverlayMode::Off;
  /// Set when the user picks a composited rendering mode via the View menu.
  bool setCompositedRenderingMode = false;
  /// Requested composited rendering mode; meaningful only while
  /// `setCompositedRenderingMode` is true.
  CompositedRenderingMode compositedRenderingMode = CompositedRenderingMode::On;
  /// Set when the user toggles the panel-layout lock via the View menu.
  bool toggleLayoutLock = false;
  /// Set when the user picks "Reset Layout" to restore the default dock layout.
  bool resetLayout = false;
};

/// Semantic command emitted by a top-level menu item.
enum class MenuBarCommand {
  OpenAbout,
  NewFile,
  OpenFile,
  OpenSamples,
  SaveFile,
  SaveFileAs,
  ExportViewportSvg,
  ExportViewportSvgWithOverlay,
  OpenSessionRecording,
  RevertFile,
  Quit,
  Undo,
  Redo,
  Cut,
  Copy,
  Paste,
  PasteInFront,
  ConvertTextToOutlines,
  Group,
  Ungroup,
  SelectAll,
  DeselectAll,
  ZoomIn,
  ZoomOut,
  ZoomToFit,
  ActualSize,
  IncreaseSourceFontSize,
  DecreaseSourceFontSize,
  ResetSourceFontSize,
  ToggleSourceFocusMode,
  ToggleTimeline,
  ToggleCompositorDebugPanel,
  ToggleCompositorTileOverlay,
  ToggleGeometryDebugOverlay,
  SetPerfOverlayOff,
  SetPerfOverlayFpsPill,
  SetPerfOverlayFullGraph,
  SetCompositedRenderingOff,
  SetCompositedRenderingFilterOnly,
  SetCompositedRenderingOn,
  ToggleLayoutLock,
  ResetLayout,
};

/// Apply an activated semantic menu command to an action accumulator.
///
/// @param activated True when the menu item was clicked.
/// @param command Semantic command represented by the menu item.
/// @param state Menu state used by focus-dependent commands.
/// @param actions Action accumulator to update.
void ApplyMenuBarCommand(bool activated, MenuBarCommand command, const MenuBarState& state,
                         MenuBarActions* actions);

/// Apply View-menu visibility toggle actions to persistent UI state.
///
/// @param actions Edge-triggered menu actions from \ref donner::editor::MenuBarPresenter::render
/// "MenuBarPresenter::render".
/// @param showCompositorDebugPanel Current Compositor Debug Info panel visibility.
/// @param perfOverlayMode Current performance overlay mode.
/// @param geometryDebugOverlay Current Geode geometry debug overlay state.
///   Optional (may be null) so callers without a document renderer skip it.
/// @param compositorTileOverlay Optional tile-overlay toggle state; null leaves it untouched.
/// @param compositedRenderingMode Optional compositing mode state; null leaves it untouched.
void ApplyViewMenuToggleActions(const MenuBarActions& actions, bool* showCompositorDebugPanel,
                                PerfOverlayMode* perfOverlayMode,
                                bool* geometryDebugOverlay = nullptr,
                                bool* compositorTileOverlay = nullptr,
                                CompositedRenderingMode* compositedRenderingMode = nullptr);

/// Renders the app's top menu bar and reports semantic actions back to the shell.
class MenuBarPresenter {
public:
  /// Draw the menus and return commands activated during this pass.
  /// @param state Availability, focus, and toggle values for the current frame.
  /// @param boldMenuFont Optional font used to emphasize menu headings.
  [[nodiscard]] MenuBarActions render(const MenuBarState& state, ImFont* boldMenuFont) const;
};

}  // namespace donner::editor
