#pragma once
/// @file
///
/// `EditorApp` is the editor's top-level shell - the mutation-seam frontend
/// that tools and the main loop interact with. Owns the `AsyncSVGDocument`,
/// the active selection, and (eventually) the active tool dispatcher.
///
/// Canvas, tool, and application writes
/// flow through `EditorApp::applyMutation()`. Tools never call mutation methods
/// such as `SVGElement::setTransform()` on attached live elements directly -
/// they build `EditorCommand`s and hand them to the editor. Incremental
/// source-pane edits use the separate guarded `AsyncSVGDocument::applySourceEdit()`
/// seam so XML source and the SVG projection stay synchronized.
///
/// This is deliberately **smaller** than the prototype's `SVGState` /
/// `EditorApp` aggregates: no path-tool wiring, no overlay document, no
/// canvas pan/zoom state (that lives at the main-loop layer where it
/// belongs). It is just enough surface for `SelectTool` to do its job.

#include <cstdint>
#include <functional>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "donner/base/Box.h"
#include "donner/base/Transform.h"
#include "donner/base/Utils.h"
#include "donner/base/Vector2.h"
#include "donner/editor/AsyncSVGDocument.h"
#include "donner/editor/AttributeWriteback.h"
#include "donner/editor/EditorCommand.h"
#include "donner/editor/ElementDependents.h"
#include "donner/editor/LockState.h"
#include "donner/editor/UndoTimeline.h"
#include "donner/svg/DonnerController.h"
#include "donner/svg/SVGElement.h"
#include "donner/svg/SVGGeometryElement.h"

namespace donner::editor {

/// Boolean-style path operation exposed by the editor path operations panel.
enum class PathOperationKind : std::uint8_t {
  Union,
  Intersect,
  SubtractFront,
  SubtractBack,
  Exclude,
};

/// Whether a path operation can currently be applied to the editor selection.
struct PathOperationAvailability {
  bool canApply = false;  ///< True when the operation button should be enabled.
  std::string reason;     ///< Short disabled-state reason for tooltips and tests.
};

/// Whether a lossless group or ungroup operation can currently be applied.
struct GroupOperationAvailability {
  bool canApply = false;  //!< Whether the requested group operation is currently permitted.
  std::string reason;     //!< Explanation when the group operation is unavailable.
};

/// Whether @p command is a geometry-changing or destructive mutation targeting
/// a locked element and must be dropped by the edit-gating path. Returns true
/// only for `SetTransform` / `DeleteElement` whose target `IsLocked` (which
/// also covers descendants of a locked group). Everything else - attribute and
/// visibility/lock toggles, inserts, text edits, document replacement - is
/// allowed, so a locked layer can still be shown/hidden, selected, and
/// unlocked.
[[nodiscard]] bool IsLockGatedCommand(const EditorCommand& command);

/// Active paint settings used by authoring tools when creating new geometry.
struct ActivePaintStyle {
  // Defaults keep new geometry visible on a dark canvas.
  std::string fill = "white";    ///< SVG fill attribute for new geometry.
  std::string stroke = "black";  ///< SVG stroke attribute for new geometry.
  Lengthd strokeWidth{1.0};      ///< SVG stroke-width, retaining the selected shape's units.
};

/// Where authoring tools insert a newly created element: a container, the child to insert before,
/// and the mapping from that container's user space to document space.
struct InsertionTarget {
  svg::SVGElement parent;  //!< Container that receives the new element.
  /// Child of \ref parent to insert before, or \c std::nullopt to append on top in paint order.
  std::optional<svg::SVGElement> referenceElement;
  /// Maps the parent's user space, where the new element's coordinates are written, to document
  /// space.
  Transform2d documentFromParent;
};

/// Top-level editor shell.
///
/// Lifetime: typically one per window. All public methods are UI-thread only.
class EditorApp {
public:
  EditorApp();
  ~EditorApp() = default;

  EditorApp(const EditorApp&) = delete;
  EditorApp& operator=(const EditorApp&) = delete;
  EditorApp(EditorApp&&) = delete;
  EditorApp& operator=(EditorApp&&) = delete;

  // ---------------------------------------------------------------------------
  // Document
  // ---------------------------------------------------------------------------

  /// Load an SVG document from a string. Replaces any current document and
  /// clears the current selection. Returns true on parse success.
  [[nodiscard]] bool loadFromString(std::string_view svgBytes);

  /// Whether a document has been loaded.
  [[nodiscard]] bool hasDocument() const { return document_.hasDocument(); }

  /// Direct access to the wrapped `AsyncSVGDocument`. Used by the main loop
  /// for `flushFrame()` and `currentFrameVersion()`, and by tests.
  [[nodiscard]] AsyncSVGDocument& document() { return document_; }

  /// Return the asynchronous document owned by the application.
  [[nodiscard]] const AsyncSVGDocument& document() const { return document_; }

  // ---------------------------------------------------------------------------
  // File I/O (Save)
  // ---------------------------------------------------------------------------

  /// The file path this document was loaded from, or `std::nullopt` if it
  /// was created from scratch. Populated by the main loop via
  /// `setCurrentFilePath` after a successful `File → Open` / argv load.
  [[nodiscard]] const std::optional<std::string>& currentFilePath() const {
    return currentFilePath_;
  }

  /// Set the path associated with the current document. Called by the main
  /// loop when a file is loaded. Clears the dirty flag.
  void setCurrentFilePath(std::string path) {
    currentFilePath_ = std::move(path);
    isDirty_ = false;
  }

  /// Clear the backing path for an untitled or built-in document.
  void clearCurrentFilePath() {
    currentFilePath_.reset();
    isDirty_ = false;
  }

  /// Whether the document has unsaved changes. Set automatically on every
  /// mutation via `applyMutation`; cleared by `setCurrentFilePath` /
  /// `markClean`.
  [[nodiscard]] bool isDirty() const { return isDirty_; }

  /// Mark the document as clean (e.g. after a successful save).
  void markClean() { isDirty_ = false; }

  /// Mark the document as dirty. The main loop calls this when the user
  /// types in the source pane, since text-pane edits don't go through
  /// `applyMutation`.
  void markDirty() { isDirty_ = true; }

  /// Record the current source text as the "clean" baseline. Used after
  /// loading or saving a document so later source edits can determine
  /// whether the in-memory text has diverged from the last persisted bytes.
  void setCleanSourceText(std::string_view sourceText) {
    cleanSourceText_.assign(sourceText);
    isDirty_ = false;
  }

  /// The last source text known to be in sync with the DOM.
  [[nodiscard]] std::string_view cleanSourceText() const UTILS_LIFETIME_BOUND {
    return cleanSourceText_;
  }

  /// Reload the last clean source baseline and clear transient document state.
  [[nodiscard]] bool revertToCleanSource();

  /// Recompute the dirty flag from the current source text. This allows the
  /// editor to clear the dirty indicator when the user undoes or edits back
  /// to the last clean baseline.
  void syncDirtyFromSource(std::string_view currentSourceText) {
    isDirty_ = currentSourceText != cleanSourceText_;
  }

  // ---------------------------------------------------------------------------
  // Mutation seam
  // ---------------------------------------------------------------------------

  /// Entry point for canvas, tool, and application DOM commands. Pushes the
  /// command onto the document's command queue; nothing is applied until
  /// `flushFrame()`. Incremental source-pane edits instead use
  /// `AsyncSVGDocument::applySourceEdit()`.
  void applyMutation(EditorCommand command) {
    // Edit-gating: locked layers (`data-donner-locked="true"` on the element or
    // an ancestor) are protected from geometry-changing edits and deletion.
    // Visibility/lock metadata toggles and selection are NOT gated, so a locked
    // layer can still be shown/hidden and unlocked. See `IsLockGatedCommand`.
    const bool requiresLockCheck = command.kind == EditorCommand::Kind::SetTransform ||
                                   command.kind == EditorCommand::Kind::DeleteElement ||
                                   command.kind == EditorCommand::Kind::ReplaceElements;
    if (requiresLockCheck && document_.hasDocument()) {
      const auto access = document_.document().tryReadAccess();
      if (!access.has_value()) {
        command.deferLayerLockCheck = true;
        document_.applyMutation(std::move(command));
        return;
      }
      if (IsLockGatedCommand(command)) {
        return;
      }
    } else if (IsLockGatedCommand(command)) {
      return;
    }
    const bool replacement = command.kind == EditorCommand::Kind::ReplaceElements;
    document_.applyMutation(std::move(command));
    if (!replacement) {
      isDirty_ = true;
    }
  }

  /// Set the visibility of @p element by toggling its `display` presentation
  /// attribute. Hiding captures the element's current author `display` value
  /// (if any) before overwriting it with `display="none"`. Showing restores
  /// that captured value when it is a genuine, non-`none` author value (e.g.
  /// `display="block"`), so a hide/show round trip does not clobber it;
  /// otherwise (no captured value, or the element was never hidden through
  /// this toggle this session) it writes `display="inline"` (a definitively
  /// visible value, observable through the computed-style visibility check).
  /// Routes through `applyMutation` so the Layers panel eye button and
  /// context menu share one code path. Visibility toggles are intentionally
  /// NOT lock-gated. Each toggle records one undo entry that restores the
  /// previous `display` value.
  /// Taken by value: this updates `hiddenElementAuthorDisplay_` and then reuses the
  /// element, so a caller passing a reference into that map could read a moved entry.
  void setElementVisible(svg::SVGElement element, bool visible);

  /// Number of cached hidden-element author-display entries. Test observable for the
  /// retention invariant enforced by `pruneHiddenElementDisplayCache`.
  [[nodiscard]] std::size_t hiddenElementAuthorDisplayCountForTesting() const {
    return hiddenElementAuthorDisplay_.size();
  }

  /// Lock or unlock @p element by toggling the `data-donner-locked` marker
  /// attribute (`"true"` to lock; unlocking removes it). Routes through
  /// `applyMutation` and records one undo entry. The lock toggle itself is NOT
  /// lock-gated, so a locked layer can always be unlocked.
  void setElementLocked(const svg::SVGElement& element, bool locked);

  /// Remove @p element and its descendants from the selection, as locking a layer does.
  void deselectElementAndDescendants(svg::SVGElement element);

  /// Restore these selection targets after the next source-backed document replacement.
  void restoreSelectionAfterNextDocumentReplace(std::vector<AttributeWritebackTarget> targets);

  /// Drain and apply any pending mutations. Called once per frame at the
  /// start of the main loop. Returns true if any commands were applied.
  bool flushFrame();

  /// Why the last refused paste was refused; empty when there is none. A paste that succeeds,
  /// loading a document and \ref clearPasteError forget it.
  [[nodiscard]] const std::string& pasteError() const { return pasteError_; }

  /// Forget the refused paste once the user has seen its reason.
  void clearPasteError() { pasteError_.clear(); }

  /**
   * Delete the current selection and record one source-level undo entry. Undo restores the
   * deleted elements and the selection they had; redo deletes them again.
   *
   * Locked elements and the document root are kept and stay selected.
   *
   * @return true if there was a deletable element in the selection.
   */
  bool deleteSelectionWithUndo();

  /// Paint-order ("z-order") move direction for \ref reorderSelectedElement.
  /// SVG paints in document order - later siblings paint on top - so
  /// "forward"/"front" move the element later among its siblings.
  enum class ZOrder : std::uint8_t {
    BringToFront,  ///< Move to the last sibling (paints on top of all siblings).
    SendToBack,    ///< Move to the first sibling (paints behind all siblings).
    BringForward,  ///< Move one position later (up one in paint order).
    SendBackward,  ///< Move one position earlier (down one in paint order).
  };

  /**
   * Reorder the single selected element among its siblings (paint/z-order),
   * recording one undoable structural edit.
   *
   * This is a pure DOM move - a single `SVGDocument::insertElement` of the
   * already-attached element to a new position before a computed reference
   * sibling - and the structured-editing reflection rewrites the source from the
   * DOM change. No source-text surgery (see CLAUDE.md "DOM-Level Editing Only").
   *
   * @param direction Which way to move the element in paint order.
   * @return true if the element moved; false if there is no single selection, the
   *   selection is the document root, or it is already at the requested extreme.
   */
  bool reorderSelectedElement(ZOrder direction);

  /**
   * Move @p element so it sits immediately before @p referenceSibling among its
   * current parent's children (or to the end when @p referenceSibling is
   * `std::nullopt`), recording one undoable structural edit. This is the
   * arbitrary-position generalization of \ref reorderSelectedElement used by the
   * Layers-panel drag-to-reorder affordance.
   *
   * Like the z-order moves it is a pure DOM `SVGDocument::insertElement` and the
   * structured-editing reflection rewrites the source (no source-text surgery).
   *
   * Refuses (returns false) when @p element is locked or the document root, when
   * @p referenceSibling is not a child of the same parent (cross-parent moves are
   * unsupported here), when @p referenceSibling *is* @p element, or when the
   * element is already in the requested position.
   *
   * @param element The element to move (selection is left to the caller).
   * @param referenceSibling Insert @p element before this sibling, or append when
   *   `std::nullopt`.
   * @return true if the element moved.
   */
  bool reorderElementBeforeSibling(svg::SVGElement element,
                                   std::optional<svg::SVGElement> referenceSibling);

  /**
   * Move \p element into \p parent before \p referenceElement as one undoable DOM edit.
   *
   * Unlike \ref reorderElementBeforeSibling, this supports cross-parent moves. It rejects roots,
   * locked subtrees, non-container parents, cycles, foreign elements, invalid references, and
   * no-op positions. Structured editing reflects the committed DOM move into source.
   *
   * @param element Element to move.
   * @param parent Destination container in the current document.
   * @param referenceElement Destination sibling, or \c std::nullopt to append.
   * @param undoLabel Label for the single undo entry.
   * @return True when the move was queued.
   */
  bool moveElementBefore(svg::SVGElement element, svg::SVGElement parent,
                         std::optional<svg::SVGElement> referenceElement,
                         std::string_view undoLabel = "Move element");

  /// Return whether the current selection can be wrapped in one lossless structural group.
  [[nodiscard]] GroupOperationAvailability groupSelectionAvailability() const;

  /// Wrap the current contiguous same-parent selection in an attribute-free `<g>`.
  bool groupSelection();

  /// Return whether the selected attribute-free `<g>` can be removed losslessly.
  [[nodiscard]] GroupOperationAvailability ungroupSelectionAvailability() const;

  /// Lift the selected attribute-free group's children into its parent.
  bool ungroupSelection();

  /**
   * Count the elements that reference what \ref deleteSelectionWithUndo would delete: the
   * deletable selection plus any group the delete would leave empty. References from inside the
   * deleted subtrees do not count. See \ref CountElementDependents for what counts as a
   * reference and how the scan is bounded.
   *
   * @param limits Work limits for the scan.
   */
  [[nodiscard]] ElementDependents deletionDependents(const DependentScanLimits& limits = {}) const;

  /**
   * Add an empty layer: a `<g id="layer-N">` child of the editing root (the root `<svg>`, or the
   * group being edited in isolation). It goes directly above, in paint order, the editing-root
   * child that holds the first selected element, or on top of every layer when nothing is
   * selected. `N` starts one past the number of `<g>` children of the editing root and increases
   * until no element defines the id and no reference or stylesheet selector names it. The new
   * layer is selected once the edit applies; the edit is one undo step.
   *
   * @param referenceScanLimits Limits for the scan for ids that references name. Ids that
   *   elements define and stylesheet selectors are always read in full; when the reference scan
   *   stops at a limit, the layer is refused, since an unscanned reference could name its id.
   * @param refusalReason When non-null, receives a user-facing reason for a refusal caused by an
   *   incomplete reference scan.
   * @return The new layer element, or \c std::nullopt when there is no source-backed document, the
   *   editing root is locked, or the reference scan is incomplete.
   */
  std::optional<svg::SVGElement> addLayer(const DependentScanLimits& referenceScanLimits = {},
                                          std::string* refusalReason = nullptr);

  /**
   * Duplicate each selected element directly above itself in paint order, as one undo step. Ids
   * inside each copy are made unique with Paste's id repair (a `_copy` suffix); references inside
   * a copy follow the copy, and references to elements outside it are kept. A selected element
   * whose ancestor is also selected is copied only as part of that ancestor. The copies are
   * selected once the edit applies.
   *
   * @param referenceScanLimits Limits for the scan for ids that references name; when it stops
   *   at a limit, nothing is duplicated (see `CloneElementsWithUniqueIds`).
   * @param refusalReason When non-null, receives a user-facing reason for that refusal.
   * @return false, with nothing changed, when the selection is empty, holds the document root or
   *   a locked element, the document is not source-backed, or the reference scan is incomplete.
   */
  bool duplicateSelection(const DependentScanLimits& referenceScanLimits = {},
                          std::string* refusalReason = nullptr);

  /**
   * Rename the single selected element's `id` to @p newId, updating every
   * internal reference so the document keeps rendering the same - one undoable
   * structural edit.
   *
   * All work is DOM-level (per CLAUDE.md "DOM-Level Editing Only"): the element's
   * `id` and every referencing attribute value (`url(#oldId)` in fill / stroke /
   * clip-path / mask / filter / markers / inline `style`, and `href` /
   * `xlink:href="#oldId"`) are changed via `SetAttributeCommand`, and the
   * structured-editing reflection rewrites the source. No source-text surgery.
   *
   * Refuses (returns false) when there is no single selection, the element is
   * locked, @p newId is empty or already used by another element, or @p newId
   * equals the current id.
   *
   * CSS `#oldId` selectors inside `<style>` blocks are rewritten as well, so
   * renames never silently break the style cascade.
   *
   * @param newId The new element id.
   * @return true if the rename was applied.
   */
  bool renameSelectedElement(std::string_view newId);

  // ---------------------------------------------------------------------------
  // Selection
  // ---------------------------------------------------------------------------

  /// All currently-selected elements, in selection order. Empty when
  /// nothing is selected. Multi-element selections come from
  /// shift+click and marquee-drag.
  [[nodiscard]] const std::vector<svg::SVGElement>& selectedElements() const { return selection_; }

  /// Single-element accessor for back-compat with single-select call
  /// sites (overlay chrome, source-pane highlight, drag writeback,
  /// inspector, etc.). Returns the *first* selected element, or
  /// `std::nullopt` if nothing is selected. Cached so the
  /// `const optional&` reference stays stable across calls.
  [[nodiscard]] const std::optional<svg::SVGElement>& selectedElement() const {
    return cachedFirstSelection_;
  }

  /// Whether anything is selected.
  [[nodiscard]] bool hasSelection() const { return !selection_.empty(); }

  /// Replace the current selection with a single element. Pass
  /// `std::nullopt` to clear.
  void setSelection(std::optional<svg::SVGElement> element);

  /// Replace the current selection with the given list. Use this for
  /// marquee-resolved multi-selects.
  void setSelection(std::vector<svg::SVGElement> elements);

  /// Select each replacement after the queued edit flushes, retaining its
  /// original element when a capacity refusal leaves the replacement detached.
  void selectReplacementsAfterNextFlush(
      std::vector<std::pair<svg::SVGElement, svg::SVGElement>> replacements) {
    pendingReplacementSelectionAfterFlush_ = std::move(replacements);
  }

  /// Add `element` to the current selection if it isn't already
  /// selected; remove it if it is. The natural Shift+click handler.
  void toggleInSelection(const svg::SVGElement& element);

  /// Append `element` to the current selection without disturbing
  /// existing entries. No-op if `element` is already selected.
  void addToSelection(const svg::SVGElement& element);

  /**
   * Enter isolated editing for a group in the current document.
   *
   * Selection and hit testing are constrained to strict descendants until
   * \ref exitGroupEdit is called. Nested groups may become the new scope.
   */
  /// Taken by value: this clears the selection, which would destroy the element a caller
  /// passing `selectedElements().front()` is naming.
  bool enterGroupEdit(svg::SVGElement group);

  /// Enter the shared definition of a rendered same-document use instance.
  bool enterUseEdit(svg::SVGElement instance);

  /// The instance through which the shared definition is being edited.
  [[nodiscard]] const std::optional<svg::SVGElement>& focusedUse() const { return focusedUse_; }

  /// Whether the isolation breadcrumb is at the shared definition's entry level.
  [[nodiscard]] bool editingUseDefinition() const {
    return focusedUse_ && useScopeDepth_ == previousEditingScopes_.size();
  }

  /// Map the definition's document space into the focused instance on the canvas.
  [[nodiscard]] Transform2d focusedInstanceFromSource() const { return focusedInstanceFromSource_; }

  /// The active focus bounds first, followed by other rendered uses of the same definition.
  std::vector<Box2d> editingFocusBounds() const;
  /// Source-to-instance mappings in the same active-then-shared order as the focus bounds.
  std::vector<Transform2d> editingFocusInstanceTransforms() const;

  /// Exit one isolated editing level and select the group that was being edited.
  bool exitGroupEdit();

  /// Current isolated group, or null when editing the full document.
  [[nodiscard]] const std::optional<svg::SVGElement>& editingScope() const { return editingScope_; }

  /// Whether p element is selectable within the current isolated group.
  [[nodiscard]] bool isElementInEditingScope(const svg::SVGElement& element) const;

  /**
   * Queue an attribute write for every selected element.
   *
   * @param attrName Attribute name to set, e.g. `"fill"`.
   * @param attrValue Attribute value to write.
   * @return true if commands were queued.
   */
  bool setAttributeOnSelection(std::string_view attrName, std::string_view attrValue);

  /**
   * Merge a single CSS declaration into each selected element's `style` attribute.
   *
   * @param propertyName CSS property name, e.g. `"fill"`.
   * @param propertyValue CSS property value, e.g. `"#112233"`.
   * @return true if commands were queued.
   */
  bool setStylePropertyOnSelection(std::string_view propertyName, std::string_view propertyValue);

  /**
   * Merge related CSS declarations into one queued style write per selected element.
   *
   * @param properties Property name/value pairs applied together. An unparseable declaration
   * prevents the entire write for that element.
   * @return true if commands were queued.
   */
  bool setStylePropertiesOnSelection(
      std::span<const std::pair<std::string_view, std::string_view>> properties);

  /**
   * Merge related CSS declarations into one queued `style` write on one element.
   *
   * Merges with a style write already queued for \p element this frame, so several writes to one
   * element before a flush compose instead of replacing each other.
   *
   * @param element Element whose `style` attribute receives the declarations.
   * @param properties Property name/value pairs applied together. An unparseable declaration
   * prevents the entire write.
   * @return true if a command was queued.
   */
  bool setStylePropertiesOnElement(
      const svg::SVGElement& element,
      std::span<const std::pair<std::string_view, std::string_view>> properties);

  /**
   * Queue a `stroke-width` style-property write for every selected element.
   *
   * @param strokeWidth Stroke width in user units. Negative values clamp to zero.
   * @return true if commands were queued.
   */
  bool setStrokeWidthOnSelection(double strokeWidth);

  /// Remember the primary selected graphic's computed paints for subsequent path creation.
  /// An empty selection leaves the last remembered paint unchanged.
  void rememberSelectionPaint();

  /// Active paint settings used by path-authoring tools for newly-created elements.
  [[nodiscard]] const ActivePaintStyle& activePaintStyle() const { return activePaintStyle_; }

  /**
   * Where a newly created element goes. The container is the group being edited in isolation, or
   * the shared definition (or a group inside it) being edited through a `<use>` instance;
   * otherwise the layer (a `<g>` child of the root) that holds the first selected element, or the
   * root when that element sits directly in the root; otherwise the topmost layer that is neither
   * locked nor hidden; otherwise the root. Within the container, the element goes directly above,
   * in paint order, the container child holding the first selected element, or on top of the
   * container when the selection is not inside it.
   *
   * A layer is skipped when it, or the root, is locked, or when it is not painted (`display: none`,
   * a hidden `visibility` or zero `opacity`), so new artwork always appears where it was drawn.
   * Inside a shared definition the target's transform includes the focused instance's placement.
   *
   * @return The target, or \c std::nullopt when there is no document; when the chosen container
   *   is locked, is an isolated group that is not painted, or is a shared definition that cannot
   *   hold children; or when its user space collapses to a line or point in document space.
   */
  [[nodiscard]] std::optional<InsertionTarget> insertionTarget() const;

  /// The container \ref insertionTarget considers, whether or not it accepts new artwork, so a
  /// refusal can point at it. Requires a document.
  [[nodiscard]] svg::SVGElement insertionContainer() const;

  /**
   * Set the active fill attribute for newly-created elements.
   *
   * @param fill SVG fill attribute value.
   */
  void setActiveFill(std::string_view fill) { activePaintStyle_.fill = std::string(fill); }

  /**
   * Set the active stroke attribute for newly-created elements.
   *
   * @param stroke SVG stroke attribute value.
   */
  void setActiveStroke(std::string_view stroke) { activePaintStyle_.stroke = std::string(stroke); }

  /**
   * Set the active stroke width for newly-created elements.
   *
   * @param strokeWidth Stroke width in user units. Negative values clamp to zero.
   */
  void setActiveStrokeWidth(double strokeWidth);

  /// Set the active stroke width for newly-created elements to \p strokeWidth, unit included.
  void setActiveStrokeWidth(const Lengthd& strokeWidth) {
    activePaintStyle_.strokeWidth = strokeWidth;
  }

  /**
   * Set the active stroke width from the leading number of a CSS or attribute value such as
   * `"2.5"`, `"3px"` or `" 4"`, parsed independently of the process locale. Leading ASCII
   * whitespace is skipped.
   *
   * @param value Stroke width text.
   * @return True if \p value starts with a number after any whitespace and the width was set.
   */
  bool setActiveStrokeWidthFromText(std::string_view value);

  /// Drop every entry from the selection. Equivalent to
  /// `setSelection(std::nullopt)` but reads better at clear sites.
  void clearSelection() { setSelection(std::nullopt); }

  /**
   * Return whether a path operation is available for the current selection.
   *
   * @param operation Operation to test.
   * @return Availability and a user-facing disabled reason.
   */
  [[nodiscard]] PathOperationAvailability pathOperationAvailability(
      PathOperationKind operation) const;

  /**
   * Queue a destructive path operation over the current selection.
   *
   * Inputs are sorted by SVG paint order before dispatching to \ref donner::ApplyPathBoolean
   * "ApplyPathBoolean" so selection click order cannot change Subtract Front / Subtract Back
   * semantics. The result is rejected if the operation is over the editor's
   * complexity limits or produces geometry outside the selected inputs' union
   * bounds.
   *
   * @param operation Operation to apply.
   * @return true if commands were queued.
   */
  bool applyPathOperation(PathOperationKind operation);

  /**
   * Return whether a compound path can be unbundled into separate path elements.
   *
   * If \p target is provided, availability is checked for that element. Otherwise the current
   * single-element selection is used.
   *
   * @param target Optional explicit path element to inspect.
   * @return Availability and a user-facing disabled reason.
   */
  [[nodiscard]] PathOperationAvailability compoundPathUnbundleAvailability(
      std::optional<svg::SVGElement> target = std::nullopt) const;

  /**
   * Queue an unbundle operation for one compound path.
   *
   * The source path is split into one path per contour, including hole/counter contours such as the
   * center of a letter D. New path elements inherit the original path's non-geometry attributes
   * except `id`, and the original path is removed after the replacement paths are inserted at the
   * same paint-order position.
   *
   * @param target Optional explicit path element to unbundle. If omitted, the current
   *   single-element selection is used.
   * @return true if commands were queued.
   */
  bool unbundleCompoundPath(std::optional<svg::SVGElement> target = std::nullopt);

  // ---------------------------------------------------------------------------
  // Hit testing
  // ---------------------------------------------------------------------------

  /// Distance outside a stroke that still hits it for a pointer, in document units.
  /// @param pixelsPerDocUnit Viewport scale that converts the tolerance from screen pixels.
  [[nodiscard]] static double StrokeHitToleranceDocument(double pixelsPerDocUnit);

  /// Find the topmost geometry element at the given document-space point,
  /// or `std::nullopt` if no element is hit. Coordinates are in the SVG
  /// canvas space (the same space as the root `<svg>` viewBox). A stroke is also hit from a few
  /// screen pixels outside its painted edge, so that thin lines stay selectable.
  /// @param documentPoint Pointer location in SVG document coordinates.
  /// @param pixelsPerDocUnit Viewport scale that converts the stroke tolerance from screen pixels.
  [[nodiscard]] std::optional<svg::SVGGraphicsElement> hitTest(const Vector2d& documentPoint,
                                                               double pixelsPerDocUnit = 1.0);

  /// Selectable painted objects at the point, front to back within the active editing scope.
  /// Strokes have the same tolerance as in \ref hitTest.
  /// @param documentPoint Pointer location in SVG document coordinates.
  /// @param pixelsPerDocUnit Viewport scale that converts the stroke tolerance from screen pixels.
  [[nodiscard]] std::vector<svg::SVGGraphicsElement> xrayHits(const Vector2d& documentPoint,
                                                              double pixelsPerDocUnit = 1.0);

  /// Find every geometry element whose painted shape intersects `documentRect`. Used by marquee
  /// selection. Returns elements in document order (root-to-leaf depth-first), so callers that care
  /// about z-order can rely on a stable sequence.
  [[nodiscard]] std::vector<svg::SVGGraphicsElement> hitTestRect(const Box2d& documentRect);

  /// Return every selectable geometry element in the document, in document order (root-to-leaf
  /// depth-first). This is the canonical "Select All" set: the same elements `hitTestRect` would
  /// return for a marquee covering the whole canvas, minus the rectangle filter. Non-geometry
  /// nodes (`<defs>`, gradients, plain containers, XML text nodes) are excluded, so it matches what
  /// marquee selection treats as selectable. Empty when there is no document.
  [[nodiscard]] std::vector<svg::SVGElement> selectableElements();

  // ---------------------------------------------------------------------------
  // Undo
  // ---------------------------------------------------------------------------

  /// Access the underlying `UndoTimeline`. Tools record begin/commit
  /// transactions on it directly; `EditorApp::undo()` below is the
  /// canonical way to *apply* undo entries because it routes them
  /// through the command queue so the mutation seam is preserved.
  [[nodiscard]] UndoTimeline& undoTimeline() { return undoTimeline_; }

  /// Return the application's recorded undo and redo timeline.
  [[nodiscard]] const UndoTimeline& undoTimeline() const { return undoTimeline_; }

  /**
   * Defer a single document-source undo entry to the next `flushFrame()`.
   *
   * The "before" source is captured now (by the caller, while the document is
   * still in sync); the "after" source is captured during the next
   * `flushFrame()` once queued geometry has been applied, and one undo entry is
   * recorded only if the source actually changed. This lets a multi-step
   * authoring gesture (e.g. a whole Pen-tool session) collapse into one
   * undoable command without the tool having to flush the frame itself, so the
   * normal per-frame source-sync path stays intact.
   *
   * @param label Human-readable undo label.
   * @param anchorElement Element used to anchor the source snapshot.
   * @param beforeSource Document source captured before the gesture began.
   * @param preserveSelection Restore the current selection on both undo and redo.
   */
  void recordDocumentSourceUndoOnNextFlush(std::string label, svg::SVGElement anchorElement,
                                           std::string beforeSource,
                                           bool preserveSelection = false);

  /**
   * Start an undo gesture: every document-source undo entry that would be recorded until
   * \ref endUndoGesture merges into one entry named \p label, so a drag that edits the document on
   * each frame undoes in one step. The document source and the selection are captured now, so call
   * this with no edits waiting to be applied. A gesture that is already open is kept.
   *
   * @param label Undo label of the merged entry.
   */
  void beginUndoGesture(std::string label);

  /// End the open undo gesture. The next `flushFrame()` records its single entry when the source
  /// changed since \ref beginUndoGesture. No-op when no gesture is open.
  void endUndoGesture();

  /// Record the open undo gesture's single entry now, or the entry of one that ended and waits
  /// for the next flush, applying queued edits first and waiting for the document if the renderer
  /// holds it. A drawing tool calls this before its press, so a gesture whose end is still
  /// deferred never takes the drawing's edits. No-op when no entry is waiting.
  void recordOpenUndoGestureBeforeDrawing();

  /**
   * Rename the open undo gesture, for a gesture whose outcome changes before it ends, such as a
   * drag that ends by removing what it moved. No-op when no gesture is open.
   *
   * @param label New undo label.
   */
  void relabelUndoGesture(std::string label) {
    if (undoGesture_.has_value()) {
      undoGesture_->label = std::move(label);
    }
  }

  /// Whether an undo gesture is open.
  [[nodiscard]] bool undoGestureOpen() const { return undoGesture_.has_value(); }

  /// Identity of the open undo gesture, or 0 when none is open. Each gesture gets a new identity,
  /// so a caller can tell whether the gesture it opened was ended elsewhere, for example by undo,
  /// redo or a document load.
  [[nodiscard]] std::uint64_t undoGestureId() const {
    return undoGesture_.has_value() ? undoGestureId_ : 0u;
  }

  /// Whether there is an entry to undo.
  [[nodiscard]] bool canUndo() const { return undoTimeline_.canUndo(); }

  /// Whether the most recently undone entry can be redone.
  [[nodiscard]] bool canRedo() const { return undoTimeline_.canRedo(); }

  /// Undo the most recent entry. An open undo gesture is ended and recorded first, so its edits
  /// are what is undone. Pops the timeline's next entry and
  /// pushes the restored transform onto the command queue as a
  /// `SetTransformCommand` - the actual DOM mutation happens on the
  /// next `flushFrame()`, keeping every DOM write on the same path.
  /// No-op if there is nothing to undo.
  void undo();

  /// Redo the most recently undone entry. An open undo gesture is ended and recorded first.
  ///
  /// Like `undo()`, the restored transform is routed through the command
  /// queue so the mutation seam is preserved. No-op unless the most recent
  /// timeline action was an undo.
  void redo();

  /**
   * Undo or redo as the user asked, with a tool draft (a shape drag or a pen path) possibly in
   * progress. The one rule for every caller that applies history actions:
   * - Redo does nothing while a draft is live: finishing it would record an undo step, which
   *   clears the redo history the press asked for.
   * - Undo first ends the draft through its normal finish, so it undoes the finished element. When
   *   that finish only discards the draft (it changes the document but records nothing), the
   *   discard is the whole undo and nothing else is undone.
   *
   * @param undo True for undo, false for redo.
   * @param draftLive Whether a tool draft is in progress.
   * @param finishDrafts Ends every live draft through its normal finish and flushes it.
   * @return Whether an undo or redo was applied.
   */
  bool applyHistoryAction(bool undo, bool draftLive, const std::function<void()>& finishDrafts);

  // ---------------------------------------------------------------------------
  // Structured editing
  // ---------------------------------------------------------------------------

  /// Enable or disable the structured-editing incremental path.
  /// When enabled, text edits that land inside a known attribute value
  /// dispatch to `SetAttributeCommand` instead of `ReplaceDocumentCommand`,
  /// preserving tree identity. Defaults to `true`; the flag remains as a
  /// runtime escape hatch while the structured-editing rollout settles.
  void setStructuredEditingEnabled(bool enabled) { structuredEditingEnabled_ = enabled; }

  /// Whether the structured-editing incremental path is active.
  [[nodiscard]] bool structuredEditingEnabled() const { return structuredEditingEnabled_; }

  // ---------------------------------------------------------------------------
  // Canvas → text writeback queue
  // ---------------------------------------------------------------------------

  /// Payload describing a completed DOM-side transform mutation that needs
  /// to be spliced into the source text. `target` is a stable path-based
  /// reference captured while the source was still in sync with the DOM;
  /// `transform` is the local (parent-space) transform that should appear
  /// in the element's `transform=` attribute.
  struct CompletedTransformWriteback {
    AttributeWritebackTarget target;
    Transform2d transform;
    std::optional<RcString> sourceTransformAttributeValue;
    bool restoreSourceTransformAttributeValue = false;
  };

  /// Source writeback information retained after an element removal completes.
  struct CompletedElementRemoveWriteback {
    AttributeWritebackTarget target;
  };

  /// Queue a transform writeback that `main.cc` will splice into the
  /// source on its next `applyPendingTransformWriteback()` call. SelectTool
  /// calls this when a drag completes; `undo()` / `redo()` call it so
  /// undoing a canvas drag restores both the DOM transform *and* the
  /// source text in lock-step. Multiple entries are preserved so grouped
  /// multi-selection undo/redo updates every participant.
  void enqueueTransformWriteback(CompletedTransformWriteback writeback) {
    pendingTransformWritebacks_.push_back(std::move(writeback));
  }

  /// Drain the oldest queued transform writeback, if any.
  [[nodiscard]] std::optional<CompletedTransformWriteback> consumeTransformWriteback() {
    if (pendingTransformWritebacks_.empty()) {
      return std::nullopt;
    }
    auto result = std::move(pendingTransformWritebacks_.front());
    pendingTransformWritebacks_.erase(pendingTransformWritebacks_.begin());
    return result;
  }

  /// Drain all queued transform writebacks. Called once per frame by
  /// `DocumentSyncController`.
  [[nodiscard]] std::vector<CompletedTransformWriteback> consumeTransformWritebacks() {
    auto result = std::move(pendingTransformWritebacks_);
    pendingTransformWritebacks_.clear();
    return result;
  }

  /// Queue an element-removal writeback that `main.cc` will splice into the
  /// source on its next drain.
  void enqueueElementRemoveWriteback(CompletedElementRemoveWriteback writeback) {
    pendingElementRemoveWritebacks_.push_back(std::move(writeback));
  }

  /// Drain any queued element-removal writebacks.
  [[nodiscard]] std::vector<CompletedElementRemoveWriteback> consumeElementRemoveWritebacks() {
    auto result = std::move(pendingElementRemoveWritebacks_);
    pendingElementRemoveWritebacks_.clear();
    return result;
  }

private:
  /// Remap selection and undo state when a flush replaces the document.
  bool reconcileDocumentReplacement(const std::optional<svg::SVGDocument>& documentBeforeFlush,
                                    const std::vector<AttributeWritebackTarget>& selectionTargets,
                                    const AsyncSVGDocument::FlushResult& documentFlush);

  /// The undo part of \ref applyHistoryAction while a draft is live: finish the drafts, and return
  /// false when that only discarded a draft, which consumes the undo.
  bool finishDraftsBeforeUndo(const std::function<void()>& finishDrafts);

  /// Restore an explicitly deferred selection after a document reparse.
  void restorePendingSelectionTargets();

  /// Complete a queued text-outline selection after the document flush.
  void resolvePendingReplacementSelection(bool documentReplaced);

  /// Refreshes `cachedFirstSelection_` after `selection_` changes so
  /// the `selectedElement()` accessor can return a stable
  /// `const optional&`. Centralized so we can't forget it on a new
  /// mutation path.
  void refreshFirstSelectionCache();

  /// Records the entry deferred by \ref recordDocumentSourceUndoOnNextFlush
  /// (when the source actually changed) and clears it. Called on every
  /// `flushFrame()`, including no-op flushes with nothing queued.
  void consumePendingDocumentSourceUndo();

  /// End an open undo gesture and record its entry now, so undo and redo act on the edits it made
  /// instead of leaving it open over the restored document.
  void recordOpenUndoGesture();

  /**
   * Record one undo entry for a Layers-panel attribute toggle, restoring the attribute's current
   * value on undo and \p valueAfter on redo. Records nothing when the value would not change.
   *
   * @param label Undo label, such as "Hide layer".
   * @param element Element whose attribute the toggle writes.
   * @param attributeName Attribute the toggle writes.
   * @param valueAfter Value the toggle writes, or `std::nullopt` when it removes the attribute.
   */
  void recordAttributeToggleUndo(std::string_view label, const svg::SVGElement& element,
                                 std::string_view attributeName,
                                 std::optional<std::string> valueAfter);

  /// Drop cached hidden-element display entries whose element is no longer
  /// attached to the live document: deleted (with or without an ancestor) via
  /// the command queue or a structured source edit, or left behind by a
  /// document replacement. Called from `flushFrame()` every frame; no-op
  /// unless the frame version advanced since the last prune.
  void pruneHiddenElementDisplayCache();

  /// Shared tail of the structural-move paths (\ref reorderSelectedElement and
  /// \ref reorderElementBeforeSibling): records an undo snapshot labelled
  /// @p undoLabel and issues the DOM `InsertElementCommand` that repositions
  /// @p element before @p referenceElement within @p parent. Always returns true.
  bool applyElementMove(svg::SVGElement element, svg::SVGElement parent,
                        std::optional<svg::SVGElement> referenceElement,
                        std::string_view undoLabel);

  struct PendingDocumentSourceUndo {
    std::string label;
    UndoSnapshot before;
  };

  AsyncSVGDocument document_;
  std::vector<svg::SVGElement> selection_;
  /// Mirrors `selection_.front()` (or `std::nullopt`) so the
  /// single-element compatibility accessor can hand out a reference.
  std::optional<svg::SVGElement> cachedFirstSelection_;
  std::optional<svg::SVGElement> editingScope_;
  std::vector<std::optional<svg::SVGElement>> previousEditingScopes_;
  std::optional<svg::SVGElement> focusedUse_;
  std::size_t useScopeDepth_ = 0;
  Transform2d focusedInstanceFromSource_;
  UndoTimeline undoTimeline_;

  // Lazily-rebuilt hit-test controller. Recreated whenever the document's
  // version counter advances past the version we built the controller for.
  std::optional<svg::DonnerController> controller_;
  std::uint64_t controllerVersion_ = 0;

  bool structuredEditingEnabled_ = true;

  std::vector<CompletedTransformWriteback> pendingTransformWritebacks_;
  std::vector<CompletedElementRemoveWriteback> pendingElementRemoveWritebacks_;
  /// Per-session memory of the author `display` value an element carried
  /// immediately before `setElementVisible` hid it, so the matching Show
  /// restores that value instead of clobbering it with `display="inline"`.
  /// `std::nullopt` for the captured value means the element had no author
  /// `display` attribute at all. The entry is kept after Show, so a Show
  /// after an undone Show restores the same value. Because each entry owns an `SVGElement` handle,
  /// a frame that detaches or replaces its element prunes the entry (see
  /// \ref pruneHiddenElementDisplayCache), so a stale handle cannot retain
  /// the removed subtree's document state.
  std::vector<std::pair<svg::SVGElement, std::optional<std::string>>> hiddenElementAuthorDisplay_;
  /// Frame version at the last hidden-element cache prune, so `flushFrame()`
  /// runs the attachment walk once per frame-version change rather than
  /// unconditionally on every frame.
  std::uint64_t hiddenElementDisplayPrunedVersion_ = 0;
  std::optional<PendingDocumentSourceUndo> pendingDocumentSourceUndo_;
  /// Entry of the open undo gesture, which absorbs every entry recorded until it ends.
  std::optional<PendingDocumentSourceUndo> undoGesture_;
  /// Identity of the last gesture opened; see \ref undoGestureId.
  std::uint64_t undoGestureId_ = 0;
  std::optional<std::vector<svg::SVGElement>> pendingSelectionAfterFlush_;
  std::optional<std::vector<std::pair<svg::SVGElement, svg::SVGElement>>>
      pendingReplacementSelectionAfterFlush_;
  std::optional<std::vector<AttributeWritebackTarget>> pendingSelectionRestoreTargets_;

  std::optional<std::string> currentFilePath_;
  std::string cleanSourceText_;
  bool isDirty_ = false;
  std::string pasteError_;
  ActivePaintStyle activePaintStyle_;
};

}  // namespace donner::editor
