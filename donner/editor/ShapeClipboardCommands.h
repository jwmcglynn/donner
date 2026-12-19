#pragma once
/// @file
///
/// Pure shape-clipboard command helpers, decoupled from ImGui and from the
/// editor shell so they can be unit-tested headlessly (see
/// `donner/editor/tests/ShapeClipboard_tests.cc`).
///
/// These functions implement the structural core of Cut/Copy/Paste/Paste-in-Front:
///
/// - `copySelectionToPayload` serializes the selected element subtrees to a
///   `ShapeClipboardPayload`. Unaffected subtrees use the document's source bytes.
///   When an id rename would break a matched author selector, only the affected
///   properties are materialized on the copied elements before serialization.
/// - `pasteShapes` parses a payload into a scratch document, inspects its parsed
///   XML/CSS DOM for `id` definitions and internal references (`href`,
///   `xlink:href`, animation timing sources, CSS `url(#id)` / `url("#id")`, and
///   `<style>` `#id` selectors),
///   deterministically renames colliding ids (`_pasted`, `_pasted2`, ...), clones
///   the repaired subtree into a wrapper `<g>` in the destination document, and
///   inserts it through `SVGDocument::insertElement` so the source store updates
///   incrementally without reparsing the destination document.

#include <cstdint>
#include <optional>
#include <span>
#include <string>
#include <vector>

#include "donner/base/xml/XMLDocument.h"
#include "donner/editor/ElementDependents.h"
#include "donner/editor/ShapeClipboardPayload.h"
#include "donner/svg/SVGDocument.h"
#include "donner/svg/SVGElement.h"

namespace donner::editor {

/// Copy an element subtree into another recording document.
xml::XMLNode CloneRecordingElement(xml::XMLDocument& doc, const xml::XMLNode& source);

/// The original text provides selector identity for its replacement outline group.
struct RecordingTextOutline {
  svg::SVGElement text;
  xml::XMLNode group;
};

/// Preserve the original text's stylesheet matches without applying artwork rules to new glyphs.
void PreserveRecordingTextSelectors(xml::XMLNode root, std::span<RecordingTextOutline> outlines,
                                    std::span<xml::XMLNode> stylesheets);

/// Clone SVG artwork into a recording, scoping its IDs and stylesheet references.
xml::XMLNode InlineRecordingArtwork(xml::XMLDocument& destination, std::string_view id,
                                    const xml::XMLNode& root);

/// Build a clipboard payload from the given selection (in paint order).
///
/// Serializes each selected element subtree from the document source store, preserving the
/// creation-time cascade for properties whose matching selectors name ids in the copied subtree.
/// Class/type-only properties remain stylesheet-driven. For in-editor elements with no source
/// mapping, the element is skipped; if no element can be serialized, returns std::nullopt.
///
/// @param document Source document (provides `source()` and bounds).
/// @param selection Elements owned by the source document, in serialization order.
/// A selection containing a foreign element is rejected before reading its contents.
/// @returns Payload, or std::nullopt if the selection is empty / unserializable.
[[nodiscard]] std::optional<ShapeClipboardPayload> copySelectionToPayload(
    const svg::SVGDocument& document, const std::vector<svg::SVGElement>& selection);

/// Where a paste should insert its fragment.
enum class PastePlacement : std::uint8_t {
  /// Default paste: append inside the root `<svg>` (or selected group) and offset
  /// the fragment by `translate(20,20)` so the new shapes are visible.
  EndOfRootOffset,
  /// Paste-in-Front: no offset; append at the end of the root so the pasted
  /// shapes paint above existing siblings.
  InFrontNoOffset,
};

/// Result of pasting a clipboard payload into a live document.
struct PasteShapesResult {
  /// Whether the paste succeeded. When false, `error` describes why and the
  /// destination document is left untouched.
  bool ok = false;

  /// Human-readable failure reason when `ok` is false.
  std::string error;

  /// Wrapper `<g>` element inserted into the destination document when `ok` is true.
  std::optional<svg::SVGElement> wrapperElement;

  /// Live pasted elements to select in paint order when `ok` is true.
  std::vector<svg::SVGElement> pastedElements;

  /// Ids of the pasted top-level elements (after id repair), in paint order.
  std::vector<std::string> pastedElementIds;

  /// Authoritative source deltas emitted by `SVGDocument::insertElement`.
  std::vector<xml::XMLSourceDelta> sourceDeltas;
};

/// Paste \p payload into \p document via DOM-first insertion.
///
/// Validates the fragment and its internal references before mutating \p document.
/// On failure, \p document is left untouched and `result.error` explains why.
///
/// @param document Destination document (must be source-backed).
/// @param payload Parsed clipboard payload.
/// @param placement Default-offset vs. in-front placement.
/// @param selectedGroup Optional single selected group/svg container to paste
///   into instead of the root (default paste only).
[[nodiscard]] PasteShapesResult pasteShapes(
    svg::SVGDocument& document, const ShapeClipboardPayload& payload, PastePlacement placement,
    const std::optional<svg::SVGElement>& selectedGroup = std::nullopt);

/// Build detached copies of \p originals in \p document for Duplicate.
///
/// Each copy reuses Paste's id repair: every id defined inside a copy is renamed with a `_copy`
/// suffix (`_copy2`, `_copy3`, ... on collision), references inside the copy that name one of
/// those ids follow the rename, and references to elements outside the copy are kept. The copies
/// are not attached; insert each one with `SVGDocument::insertElement` (normally through an
/// `InsertElement` editor command) to add it to the document.
///
/// Every original is checked with \ref CanCloneElement before any copy is created, so a refusal
/// leaves nothing behind in the document.
///
/// A new id is never one that an element defines, a reference names (even a dangling one), or a
/// stylesheet selector names, so a copy never captures a reference meant for something else.
///
/// Properties supplied through stylesheet rules keyed on a renamed id (`#r`, `#r rect`) are
/// materialized on the affected copied elements. Parsed selector matching includes loaded imports
/// and nested selector functions. Unrelated class/type-only properties remain live.
/// Animation timing references (`begin="r.click"`) inside a copy follow ids defined in the copy.
/// References to ids outside the copy keep their authored target.
///
/// @param document Document that owns \p originals; the copies are created in it.
/// @param originals Elements to copy.
/// @param referenceScanLimits Limits for the scan for ids that references name. When it stops at
///   a limit, nothing is copied, since an unscanned reference could name a new id.
/// @param refusalReason When non-null, receives a user-facing reason for that refusal.
/// @returns One detached copy per original in the same order, or an empty vector, with nothing
///   created, when any original fails \ref CanCloneElement or the reference scan is incomplete.
[[nodiscard]] std::vector<svg::SVGElement> CloneElementsWithUniqueIds(
    svg::SVGDocument& document, std::span<const svg::SVGElement> originals,
    const DependentScanLimits& referenceScanLimits = {}, std::string* refusalReason = nullptr);

/// Whether \ref CloneElementsWithUniqueIds can copy \p element: it has an XML node and its tag
/// names an SVG element type with a standalone factory. Filter primitives and animation elements
/// have none (they only exist inside their parent effect or target), so they cannot be duplicated
/// on their own.
[[nodiscard]] bool CanCloneElement(const svg::SVGElement& element);

}  // namespace donner::editor
