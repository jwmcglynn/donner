#pragma once
/// @file
///
/// `EditorCommand` is the discriminated union of every UI-thread→DOM mutation
/// in the editor. New tools (path, node-edit, etc.) extend this variant as
/// they land - one new case per logical operation, NOT one per ECS write.
///
/// Canvas, tool, and application writes flow through
/// `EditorApp::applyMutation()`, which pushes an `EditorCommand` onto the
/// per-frame `CommandQueue`. The queue drains and coalesces at frame
/// boundaries. Incremental source-pane edits use the separate guarded
/// `AsyncSVGDocument::applySourceEdit()` seam; see \ref EditorArchitecture.

#include <cstdint>
#include <optional>
#include <string>
#include <vector>

#include "donner/base/Transform.h"
#include "donner/base/xml/XMLDocument.h"
#include "donner/editor/ShapeClipboardPayload.h"
#include "donner/svg/SVGElement.h"

namespace donner::editor {

/// Discriminated union of queued editor DOM mutations. Coalescing rules in
/// `CommandQueue` are keyed off `kind` plus the command's payload. Immediate
/// structured source edits are not represented by this type.
///
/// Commands carry `svg::SVGElement` handles rather than raw ECS entities
/// so the editor never has to touch the registry directly - every
/// payload value comes from a public SVG-level API (`EditorApp::hitTest`,
/// tree traversal, `querySelector`) and every applied mutation goes
/// through public `SVGElement` / `SVGGraphicsElement` methods.
struct EditorCommand {
  /// Operation represented by an editor command.
  enum class Kind : std::uint8_t {
    /// Set the element's transform attribute. Used by SelectTool drag and
    /// undo/redo replay. Coalesces by element identity at flush time -
    /// multiple SetTransform commands targeting the same element collapse
    /// into the most-recently-queued one.
    SetTransform,

    /// Replace the entire document by re-parsing the given bytes. Used by
    /// file load and by the text-editor pane's typing → full-regen path.
    /// Exclusive: drains the queue of every prior command (which would
    /// reference now-invalid elements).
    ReplaceDocument,

    /// Set a single attribute on the element. Used by the structured-
    /// editing writeback path when a tool modifies an attribute
    /// value. Coalesces by element plus qualified attribute name (so `href`
    /// and `xlink:href` are distinct) - successive SetAttribute commands for
    /// the same element and attribute collapse to the most-recently-queued value.
    SetAttribute,

    /// Remove a single attribute from the element (DOM-level). Used to clear a
    /// marker attribute rather than leaving a falsy value behind - e.g. unlocking
    /// a layer removes `data-donner-locked` instead of writing `="false"`. No-op
    /// if the attribute is absent. Not coalesced.
    RemoveAttribute,

    /// Insert `element` as a child of `parentElement`, optionally before
    /// `referenceElement`. Used by authoring tools that create new DOM
    /// nodes. Not coalesced.
    InsertElement,

    /// Replace every element in one text-to-outline selection as a single
    /// all-or-nothing batch. Not coalesced.
    ReplaceElements,

    /// Detach the element from its parent, making it invisible to the
    /// renderer. The ECS entity itself is NOT destroyed - it stays in
    /// the registry, just orphaned. This is a "soft delete" so any
    /// in-flight references (stale selection, undo snapshots) stay
    /// valid. Not coalesced.
    DeleteElement,

    /// Paste a shape-clipboard payload into the live document via DOM-first
    /// insertion (`pasteShapes`). Not coalesced. See
    /// `donner/editor/ShapeClipboardCommands.h`.
    PasteShapes,

    /// Insert a `<text>` element carrying `textContent` as a child of
    /// `parentElement`, optionally before `referenceElement`. Used by the
    /// Text authoring tool (`TextTool`). The element's text content is set
    /// from `textContent` and the element is then attached exactly like
    /// InsertElement. Not coalesced.
    InsertText,

    /// Replace the element's text content with `textContent` (the element is
    /// a `<text>` or `<tspan>`). Used by the text-property inspector's
    /// content field. Coalesces by element identity at flush time -
    /// successive SetTextContent commands targeting the same element collapse
    /// to the most-recently-queued value, like SetTransform.
    SetTextContent,
  };

  Kind kind = Kind::SetTransform;  //!< Operation used to interpret the command payload.

  /// One source element and its fully detached replacement subtree.
  struct ElementReplacement {
    svg::SVGElement parent;
    svg::SVGElement original;
    svg::SVGElement replacement;
  };

  /// Target element for SetTransform and DeleteElement. `std::nullopt`
  /// for ReplaceDocument.
  std::optional<svg::SVGElement> element;

  /// Parent element for InsertElement.
  std::optional<svg::SVGElement> parentElement;

  /// Optional sibling for InsertElement; inserted before this element
  /// when present, otherwise appended to the parent.
  std::optional<svg::SVGElement> referenceElement;

  /// Selection-wide replacement payload for ReplaceElements.
  std::vector<ElementReplacement> replacements;

  /// SetTransform payload. Default-constructed for ReplaceDocument /
  /// DeleteElement.
  Transform2d transform;

  /// ReplaceDocument payload. Empty for SetTransform / DeleteElement.
  /// Stored by value because the source buffer (TextEditor or file
  /// contents) may go out of scope before the queue flushes.
  std::string bytes;

  /// ReplaceDocument payload: preserve the undo timeline if this reparse
  /// is the only ReplaceDocument in the flushed batch. Used by the
  /// editor's self-initiated source writeback path, which reparses to
  /// refresh XML source offsets without representing a new user-authored
  /// document baseline.
  bool preserveUndoOnReparse = false;

  /// Source-pane recovery admission, rechecked before queue coalescing.
  struct SourceRecoveryState {
    std::uint64_t documentGeneration = 0;  ///< Document incarnation admitted at queue time.
    std::uint64_t sourceVersion = 0;       ///< Raw draft revision admitted at queue time.

    /// Whether both states admit recovery for the same document incarnation and source revision.
    bool operator==(const SourceRecoveryState&) const = default;
  };

  /// Present only for a source-pane recovery tied to the current draft and parser policy.
  std::optional<SourceRecoveryState> sourceRecoveryState;

  /// Recheck layer locks at flush because the app could not read them while queueing geometry.
  bool deferLayerLockCheck = false;

  /// SetAttribute payload: the attribute name (e.g. "transform", "fill").
  std::string attributeName;

  /// SetAttribute payload: the attribute's namespace prefix (e.g. "xlink" for
  /// `xlink:href`), empty for an unprefixed attribute.
  std::string attributeNamespacePrefix;

  /// SetAttribute payload: the new attribute value.
  std::string attributeValue;

  /// One source-preserving byte-span edit relative to an element's text/CDATA child (or element
  /// body range when `childIndex` is unset). Applied through
  /// `SVGDocument::replaceElementTextSpans`.
  using TextSpanEdit = xml::XMLTextSpanEdit;

  /// InsertText / SetTextContent payload: the text content to apply. Stored
  /// by value because the source string (default content or inspector
  /// buffer) may go out of scope before the queue flushes.
  std::string textContent;

  /// Optional targeted source-span edits for SetTextContent (e.g. `<style>` id renames that
  /// preserve CDATA wrappers, combinators, and surrounding bytes).
  std::vector<TextSpanEdit> textSpanEdits;

  /// Builds a SetTransform command.
  static EditorCommand SetTransformCommand(svg::SVGElement element, const Transform2d& transform) {
    EditorCommand cmd;
    cmd.kind = Kind::SetTransform;
    cmd.element = std::move(element);
    cmd.transform = transform;
    return cmd;
  }

  /// Builds a ReplaceDocument command from owned bytes.
  static EditorCommand ReplaceDocumentCommand(std::string bytes,
                                              bool preserveUndoOnReparse = false) {
    EditorCommand cmd;
    cmd.kind = Kind::ReplaceDocument;
    cmd.bytes = std::move(bytes);
    cmd.preserveUndoOnReparse = preserveUndoOnReparse;
    return cmd;
  }

  /// Builds a SetAttribute command.
  static EditorCommand SetAttributeCommand(svg::SVGElement element, std::string name,
                                           std::string value) {
    EditorCommand cmd;
    cmd.kind = Kind::SetAttribute;
    cmd.element = std::move(element);
    cmd.attributeName = std::move(name);
    cmd.attributeValue = std::move(value);
    return cmd;
  }

  /// Builds a SetAttribute command for a namespace-prefixed attribute such as
  /// `xlink:href`; the prefix is preserved when the attribute is written.
  static EditorCommand SetPrefixedAttributeCommand(svg::SVGElement element,
                                                   std::string namespacePrefix, std::string name,
                                                   std::string value) {
    EditorCommand cmd = SetAttributeCommand(std::move(element), std::move(name), std::move(value));
    cmd.attributeNamespacePrefix = std::move(namespacePrefix);
    return cmd;
  }

  /// Builds a RemoveAttribute command (DOM-level attribute removal).
  static EditorCommand RemoveAttributeCommand(svg::SVGElement element, std::string name) {
    EditorCommand cmd;
    cmd.kind = Kind::RemoveAttribute;
    cmd.element = std::move(element);
    cmd.attributeName = std::move(name);
    return cmd;
  }

  /// Builds an InsertElement command.
  static EditorCommand InsertElementCommand(
      svg::SVGElement parent, svg::SVGElement element,
      std::optional<svg::SVGElement> reference = std::nullopt) {
    EditorCommand cmd;
    cmd.kind = Kind::InsertElement;
    cmd.parentElement = std::move(parent);
    cmd.element = std::move(element);
    cmd.referenceElement = std::move(reference);
    return cmd;
  }

  /// Builds one command for an all-or-nothing selection conversion.
  static EditorCommand ReplaceElementsCommand(std::vector<ElementReplacement> replacements) {
    EditorCommand cmd;
    cmd.kind = Kind::ReplaceElements;
    cmd.replacements = std::move(replacements);
    return cmd;
  }

  /// Builds a DeleteElement command.
  static EditorCommand DeleteElementCommand(svg::SVGElement element) {
    EditorCommand cmd;
    cmd.kind = Kind::DeleteElement;
    cmd.element = std::move(element);
    return cmd;
  }

  /// PasteShapes payload: parsed clipboard fragment and placement mode.
  ShapeClipboardPayload pastePayload;
  bool pasteInFront = false;

  /// Builds a PasteShapes command for DOM-first insertion.
  static EditorCommand PasteShapesCommand(
      ShapeClipboardPayload payload, bool inFront = false,
      std::optional<svg::SVGElement> selectedGroup = std::nullopt) {
    EditorCommand cmd;
    cmd.kind = Kind::PasteShapes;
    cmd.pastePayload = std::move(payload);
    cmd.pasteInFront = inFront;
    cmd.parentElement = std::move(selectedGroup);
    return cmd;
  }

  /// Builds an InsertText command. `textElement` should be a freshly-created
  /// `<text>` element; its text content is set to `content` when applied.
  static EditorCommand InsertTextCommand(svg::SVGElement parent, svg::SVGElement textElement,
                                         std::string content,
                                         std::optional<svg::SVGElement> reference = std::nullopt) {
    EditorCommand cmd;
    cmd.kind = Kind::InsertText;
    cmd.parentElement = std::move(parent);
    cmd.element = std::move(textElement);
    cmd.textContent = std::move(content);
    cmd.referenceElement = std::move(reference);
    return cmd;
  }

  /// Builds a SetTextContent command.
  static EditorCommand SetTextContentCommand(svg::SVGElement element, std::string content) {
    EditorCommand cmd;
    cmd.kind = Kind::SetTextContent;
    cmd.element = std::move(element);
    cmd.textContent = std::move(content);
    return cmd;
  }

  /// Builds a SetTextContent command with targeted source-span edits that preserve untouched
  /// XML bytes (such as CDATA sections and `>` combinators inside `<style>`).
  static EditorCommand SetTextContentWithSpansCommand(svg::SVGElement element, std::string content,
                                                      std::vector<TextSpanEdit> spanEdits) {
    EditorCommand cmd = SetTextContentCommand(std::move(element), std::move(content));
    cmd.textSpanEdits = std::move(spanEdits);
    return cmd;
  }
};

}  // namespace donner::editor
