#pragma once
/// @file
///
/// Helpers for keeping the source pane, command queue, and DOM parse state
/// in sync when editor-owned code writes bytes back into the text buffer.

#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <vector>

#include "donner/editor/EditorApp.h"
#include "donner/editor/SourceEditIntent.h"

namespace donner::editor {

/// Outcome from dispatching a source-pane text change.
struct DispatchSourceTextChangeResult {
  /// True when the change was applied to the live document or queued as an editor command.
  bool dispatchedMutation = false;

  /// True when the change matched the editor's most recent self-initiated
  /// writeback and was intentionally ignored to avoid a feedback loop.
  bool skippedSelfWriteback = false;

  /// True when a limit of the document refused the change. The document keeps its last source, the
  /// reason is its parse error, and `previousSourceText` is that source instead of the new text.
  /// The next change has to be passed as an edit of `previousSourceText`.
  bool refusedAtLimit = false;
};

/// Queue the editor-side sync for source text that was written by the
/// editor itself (drag-end transform writeback, delete-element patch...).
///
/// Self-generated writebacks happen AFTER the DOM has already been
/// mutated by the editor. Re-classifying the text patch back onto that
/// live DOM would be redundant, and worse, it would leave every
/// `XMLNode` source range at its pre-patch offsets. A later source edit
/// or writeback can then map a changed byte offset onto the next
/// sibling. Always queue a preserving reparse instead: the source ranges
/// refresh, undo remains intact, and the compositor's structural-remap
/// path keeps unchanged layer caches usable when the tree shape is
/// stable.
///
/// Updates both source baselines so subsequent user edits diff against
/// the new text, and records the exact bytes so the text-change
/// debouncer recognizes the self-initiated `setText()` echo and
/// suppresses a duplicate dispatch.
///
void QueueSourceWritebackReparse(EditorApp& app, std::string_view newSource,
                                 std::string* previousSourceText,
                                 std::optional<std::string>* lastWritebackSourceText);

/// Route a source-pane text change through XML structured editing or full reparse.
///
/// Self-initiated writebacks recorded via `QueueSourceWritebackReparse()` are
/// filtered out here so the source-pane change signal does not enqueue a
/// second `ReplaceDocumentCommand` for the same bytes.
DispatchSourceTextChangeResult DispatchSourceTextChange(
    EditorApp& app, std::string_view newSource, std::string* previousSourceText,
    std::optional<std::string>* lastWritebackSourceText);

/// Route source-pane edit intents through XML structured editing or full reparse.
DispatchSourceTextChangeResult DispatchSourceEditIntents(
    EditorApp& app, const std::vector<SourceEditIntent>& intents, std::string_view newSource,
    std::string* previousSourceText, std::optional<std::string>* lastWritebackSourceText);

/// Commit a revision-bound structured source command before mirroring its delta into the editor.
/// @param app Active editor document owner.
/// @param edit Planned byte edit against the current document.
/// @param sourceVersion Expected document-source revision.
/// @return The authoritative document delta if the command was applied.
std::optional<xml::XMLSourceDelta> CommitStructuredSourceEdit(EditorApp& app,
                                                              const SourceEditIntent& edit,
                                                              std::uint64_t sourceVersion);

/// Commit an ordered batch of non-overlapping structured source edits against the current document.
///
/// Edits must be ordered by ascending original byte offset. Each edit is applied incrementally on
/// the live DOM without escalating a multi-edit move across intervening XML elements into a
/// document-wide reparse; on any failure, the document is restored to its pre-batch source.
///
/// @param app Active editor document owner.
/// @param edits Non-overlapping byte edits in ascending offset order against the initial source.
/// @param sourceVersion Expected initial document-source revision.
/// @return Authoritative document deltas in application order, or std::nullopt on failure.
std::optional<std::vector<xml::XMLSourceDelta>> CommitStructuredSourceEdits(
    EditorApp& app, std::span<const SourceEditIntent> edits, std::uint64_t sourceVersion);

}  // namespace donner::editor
