#pragma once
/// @file
///
/// `AsyncSVGDocument` is the editor-owned wrapper around `svg::SVGDocument`.
/// It gates canvas, tool, and application mutations through the `CommandQueue`,
/// applies incremental source-pane edits through a separate guarded seam, and
/// provides the snapshot hand-off to the render thread.
///
/// The editor now renders on a dedicated `RenderWorker` thread. The worker
/// shares the live document registry under ConcurrentDom access guards, while
/// frame-version and document-generation counters let the UI discard stale
/// results and preserve valid compositor state across structural reparses.

#include <atomic>
#include <cstdint>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <unordered_map>
#include <utility>
#include <vector>

#include "donner/base/EcsRegistry.h"
#include "donner/base/ParseDiagnostic.h"
#include "donner/base/xml/XMLDocument.h"
#include "donner/base/xml/XMLParser.h"
#include "donner/base/xml/XMLSourceStore.h"
#include "donner/editor/CommandQueue.h"
#include "donner/svg/SVGDocument.h"

namespace donner::editor {

/// Wraps an `svg::SVGDocument` and the editor's per-frame command queue.
///
/// Lifetime: owned by `EditorApp` (one per editor session). All public
/// methods must be called from the UI thread; the only thread-safe
/// operation is `currentFrameVersion()` which the render thread can poll.
class AsyncSVGDocument {
public:
  /// Outcome of applying queued document mutations.
  struct FlushResult {
    bool appliedCommands = false;
    /// True only when every applied command changed an element transform. An overlay guide captured
    /// before a drag may be safely projected through these version advances without rereading clip
    /// resources; any other edit invalidates that immutable guide cache.
    bool onlyTransformCommands = false;
    bool replacedDocument = false;
    bool preserveUndoOnReparse = false;
    /// A failed replacement batch restored its exact pre-command source.
    bool rolledBackReplacementBatch = false;
    /// A prior command in this flush still changed source before that rollback.
    bool hadPriorAppliedCommandsOnRollback = false;
    /// True when at least one flushed command removed an element from the live document.
    bool removedElements = false;
    /// Entities whose existing rendered pixels may have changed because of an incremental command.
    std::vector<Entity> cacheInvalidatedElements;
    /// Newly pasted elements to select after a DOM-first `PasteShapes` command.
    std::vector<svg::SVGElement> pastedElements;
    /// Why a `PasteShapes` command was refused; empty when none was. Set even when the flush
    /// applied nothing.
    std::string pasteError;
    std::vector<xml::XMLSourceDelta> sourceDeltas;
  };

  AsyncSVGDocument();
  ~AsyncSVGDocument() = default;

  AsyncSVGDocument(const AsyncSVGDocument&) = delete;
  AsyncSVGDocument& operator=(const AsyncSVGDocument&) = delete;
  AsyncSVGDocument(AsyncSVGDocument&&) = delete;
  AsyncSVGDocument& operator=(AsyncSVGDocument&&) = delete;

  /// Replace the inner document. Clears any pending commands - they would
  /// reference now-invalid entities. Bumps the frame version.
  void setDocument(svg::SVGDocument document);

  /// Whether this document was loaded or fully reparsed with the editor's established policy.
  [[nodiscard]] bool usesEditorParserForSourceRecovery() const;

  /// Current source-pane recovery identity, available only while the original policy is intact.
  [[nodiscard]] std::optional<EditorCommand::SourceRecoveryState> sourceRecoveryState() const;

  /// Outcome of `setDocumentMaybeStructural`. `FullReplace` means the new
  /// doc differs structurally from the current one (or there was no
  /// current one) and every consumer of the old entity space must treat
  /// their state as invalid - identical to `setDocument`'s contract.
  /// `Structural` means the new doc has the same XML shape and element
  /// ids, and the entity remap carried via the next `RenderRequest`
  /// lets downstream consumers (the compositor) preserve their caches.
  enum class ReplaceKind : uint8_t { FullReplace, Structural };

  /// Like `setDocument`, but builds a structural entity remap against
  /// the current document first. If the remap is non-empty (trees match
  /// by tag name + id at every step), the replacement is tagged as
  /// `Structural` - the next `RenderRequest` carries the remap so the
  /// compositor can call `remapAfterStructuralReplace` instead of
  /// `resetAllLayers(documentReplaced=true)`, preserving cached layer
  /// bitmaps and segments across the swap. The current editor canvas
  /// size is also carried forward for structural replacements so the
  /// next render does not dirty every cache with a redundant resize.
  /// If the trees differ (user
  /// edited the source pane to change shape, etc.) the remap is empty
  /// and we fall back to the standard `setDocument` path.
  ReplaceKind setDocumentMaybeStructural(svg::SVGDocument newDocument);

  /// Take ownership of the pending structural remap produced by the
  /// most recent `setDocumentMaybeStructural(Structural)` call. Returns
  /// an empty map if the last replacement was a `FullReplace` or nothing
  /// has been replaced since the last consumption. Called by
  /// `RenderCoordinator` when assembling the next `RenderRequest`.
  std::unordered_map<Entity, Entity> consumePendingStructuralRemap() {
    return std::move(pendingStructuralRemap_);
  }

  /// Whether a document has been loaded yet.
  [[nodiscard]] bool hasDocument() const { return document_.has_value(); }

  /// Direct access to the inner document. UI thread only. The render thread
  /// should hold the snapshot returned by `acquireRenderSnapshot()` instead.
  [[nodiscard]] svg::SVGDocument& document() { return *document_; }

  /// Return the current parsed SVG document under the caller's document-access policy.
  [[nodiscard]] const svg::SVGDocument& document() const { return *document_; }

  /// Push a command onto the per-frame queue. UI thread only.
  void applyMutation(EditorCommand command) { queue_.push(std::move(command)); }

  /**
   * Apply an incremental source edit directly to the current document.
   *
   * Unlike \ref EditorCommand::Kind::ReplaceDocument, this preserves document identity and routes
   * the edit through `donner/base/xml` so the XML source store owns both source bytes and emitted
   * SVG mutations.
   *
   * @param intent Source edit request.
   */
  xml::ApplySourceEditResult applySourceEdit(const xml::XMLEditIntent& intent);

  /// Publish the diagnostic of the document's own source in place of the last one, which is about
  /// an edit that was refused and that the user has taken back.
  void discardRefusedEditDiagnostic();

  /// Direct access to the command queue. Tools push via `applyMutation`;
  /// this accessor exists for tests and for the main loop's `flushFrame`.
  [[nodiscard]] CommandQueue& queue() { return queue_; }

  /// Whether any document mutations are queued for the next frame flush.
  [[nodiscard]] bool hasPendingMutations() const { return !queue_.empty(); }

  /// Drain and apply any pending commands. Called once per frame at the
  /// start of the main loop. Returns true if any commands were applied
  /// (so the caller can decide whether to re-render).
  ///
  /// Bumps the frame version when commands are applied OR when the document
  /// itself was replaced via `setDocument` since the last flush.
  bool flushFrame();

  /// Metadata from the most recent `flushFrame()` call.
  [[nodiscard]] const FlushResult& lastFlushResult() const { return lastFlushResult_; }

  /// True while flushed source deltas wait for the source pane to mirror them.
  [[nodiscard]] bool hasUnmirroredSourceDeltas() const {
    return unmirroredSourceDeltasOverflowed_ || !unmirroredSourceDeltas_.empty();
  }

  /**
   * Take the source deltas flushed since the previous call, in application order.
   *
   * Every `flushFrame()` resets `lastFlushResult()`, including a no-op flush, so a tool that
   * flushes its own edit and is followed by any other flush would otherwise lose the deltas before
   * the source pane mirrors them. These accumulate until taken. Replacing the document discards
   * them, because they describe source that no longer exists.
   *
   * Hosts without a source pane never take them, so at most `kMaxUnmirroredSourceDeltas` are kept.
   * Past that the list is dropped and this returns `std::nullopt` once: the caller must mirror the
   * whole source instead.
   */
  [[nodiscard]] std::optional<std::vector<xml::XMLSourceDelta>> takeUnmirroredSourceDeltas() {
    if (std::exchange(unmirroredSourceDeltasOverflowed_, false)) {
      return std::nullopt;
    }
    return std::exchange(unmirroredSourceDeltas_, {});
  }

  /// Most flushed source deltas kept for `takeUnmirroredSourceDeltas()` before they are dropped.
  static constexpr std::size_t kMaxUnmirroredSourceDeltas = 4096;

  /// Advances on every change that can alter a clip guide without changing the selected
  /// element's transform. Unlike lastFlushResult(), survives no-op frame flushes.
  [[nodiscard]] std::uint64_t nonTransformRevision() const { return nonTransformRevision_; }

  /// Generation counter bumped only when `setDocument` replaces the inner
  /// SVGDocument (e.g. `ReplaceDocumentCommand` on source-pane edits). The
  /// inner document's storage address is stable across a replacement (the
  /// optional lives inside this object), so pointer-identity is NOT a
  /// reliable "is this the same document" check - consumers that cache
  /// per-document state (like the compositor's `activeHints_` backing an
  /// entity space) need this counter to know when to tear that state down.
  ///
  /// Distinct from `frameVersion_`: the frame counter bumps on every
  /// mutation (including every drag frame's `SetTransformCommand`), which
  /// would be catastrophic to treat as a document replacement.
  [[nodiscard]] std::uint64_t documentGeneration() const {
    return documentGeneration_.load(std::memory_order_acquire);
  }

  /// Monotonic frame version counter. Bumped on every state change visible
  /// to the renderer (mutation flush or document replacement). The render
  /// thread polls this to detect updates without locking the document.
  [[nodiscard]] std::uint64_t currentFrameVersion() const {
    return frameVersion_.load(std::memory_order_acquire);
  }

  /// Adopt font resolutions while the renderer and preview worker are idle. The frame version
  /// advances, but document generation, authored source, and undo history do not change.
  bool refreshFontResources();

  /**
   * Advance playback without changing source, document identity, or the command queue.
   * Returns false when document access is busy or the time is unchanged.
   * @param seconds Finite document time in seconds.
   */
  bool setAnimationTime(double seconds);

  /// Start a fresh animation session without source edits; retry when document access is busy.
  bool restartAnimations();

  /// Non-blocking snapshot of the document's animation clock and next frame boundary.
  struct AnimationFrameSchedule {
    /// True when document access succeeded without blocking.
    bool available = false;
    /// Current document time in seconds when `available` is true.
    double currentTime = 0.0;
    /// Next change time from `AnimationSystem::nextAnimationFrameTime()`.
    std::optional<double> nextFrameTime;
  };

  struct PreviewRange {
    double duration = 0;  ///< Finite timeline or common loop length in seconds, zero if unknown.
    bool loops = false;
  };

  /// Resolve the transport range without waiting for the render thread.
  [[nodiscard]] std::optional<PreviewRange> previewRange();

  /// Query the next animation boundary without blocking on a busy render worker.
  [[nodiscard]] AnimationFrameSchedule nextAnimationFrameSchedule();

  /// Deliver a preview mouse event without an authored edit. Busy access is retried by the caller.
  /// @param type Mouse event to deliver. @param target Hit element in the current document.
  /// @return True when an animation interval changed.
  bool dispatchMouseEvent(svg::EventType type, const svg::SVGElement& target,
                          std::span<const svg::SVGElement> instancePath = {});

  /// Frame-boundary font adoption identity, distinct from the manager's individual face counter.
  [[nodiscard]] std::uint64_t fontResourceRevision() const { return fontResourceRevision_; }

  /// Test hook: re-parse @p svgBytes into a fresh document via `SVGParser`. On failure the
  /// existing document is left intact and `lastParseError()` returns the parser's diagnostic, so
  /// the caller can surface a line and reason in a text editor.
  /// @param svgBytes SVG source bytes to parse.
  /// @return True when the source parsed and replaced the document.
  [[nodiscard]] bool loadFromString(std::string_view svgBytes);

  /// The diagnostic from the most recent failed `loadFromString` /
  /// `ReplaceDocumentCommand`. Cleared on every successful parse - so
  /// `has_value()` is the live "is the source pane currently invalid?"
  /// signal.
  [[nodiscard]] const std::optional<ParseDiagnostic>& lastParseError() const {
    return lastParseError_;
  }

  /// All warnings and the fatal error, if any, published by the most recent parse operation.
  [[nodiscard]] const std::vector<ParseDiagnostic>& parseDiagnostics() const {
    return parseDiagnostics_;
  }

  /// Monotonic revision for \ref parseDiagnostics.
  [[nodiscard]] std::uint64_t parseDiagnosticsRevision() const { return parseDiagnosticsRevision_; }

private:
  std::uint64_t fontResourceRevision_ = 0;
  // Apply a single (already-coalesced) command. SetTransform finds the
  // target element via the document's Registry and calls
  // LayoutSystem::setRawEntityFromParentTransform; ReplaceDocument
  // re-parses the bytes into a fresh SVGDocument and replaces `document_`.
  void applyOne(const EditorCommand& command);

  /// Apply a text-outline selection as one all-or-nothing source/DOM edit.
  void applyReplacementBatch(const EditorCommand& command);

  /// Insert newly authored text and mirror its initial content into source.
  void applyInsertText(const EditorCommand& command);

  /// Paste clipboard shapes into the document DOM and collect emitted source deltas.
  void applyPasteShapes(const EditorCommand& command);

  /// Replace the entire document from serialized SVG bytes.
  void applyReplaceDocument(const EditorCommand& command);

  /// Apply SetTransform, SetAttribute, RemoveAttribute, InsertElement, or DeleteElement.
  void applyElementMutation(const EditorCommand& command);

  /// Apply SetTextContent via source-preserving span edits when provided, else full text replace.
  void applySetTextContent(const EditorCommand& command);

  /// Apply an admitted queued command; return true if rollback invalidated later handles.
  bool applyQueuedCommand(EditorCommand& command,
                          std::unordered_map<Entity, Entity>& activeStructuralRemap);

  /// Count a leading contiguous run of DeleteElement commands eligible for batched removal.
  [[nodiscard]] std::size_t countContiguousDeleteBatch(
      std::span<const EditorCommand> remaining) const;

  /// Apply a contiguous run of DeleteElement commands in one batched source-store pass.
  void applyDeleteBatch(std::span<EditorCommand> run,
                        const std::unordered_map<Entity, Entity>& activeStructuralRemap);

  /// Accumulate flush metadata only after deferred admission accepts the command.
  void recordAppliedCommand(const EditorCommand& command);

  /// Remap any element handles in `command` through a structural writeback replacement.
  void remapCommandTargets(EditorCommand* command, const std::unordered_map<Entity, Entity>& remap);

  void publishParseDiagnostics(std::vector<ParseDiagnostic> warnings,
                               std::optional<ParseDiagnostic> fatalError);

  std::optional<svg::SVGDocument> document_;
  struct SourceRecoveryPolicy {
    xml::XMLParser::Options parserOptions;
    xml::XMLSourceStore::ResourceLimits sourceLimits;
    std::weak_ptr<const xml::XMLSourceStore> sourceStore;
    svg::SVGDocument::ResourcePolicySnapshot resources;
    bool matchesSource(const xml::XMLDocument& document) const;
  };
  /// Capture only after an editor-owned parse; foreign installations clear this binding.
  void captureSourceRecoveryPolicy();
  std::optional<SourceRecoveryPolicy> sourceRecoveryPolicy_;
  CommandQueue queue_;
  std::atomic<std::uint64_t> frameVersion_{0};
  std::atomic<std::uint64_t> documentGeneration_{0};
  std::uint64_t nonTransformRevision_ = 0;

  /// Remap from the previous document's entity ids to the current
  /// document's entity ids, populated by `setDocumentMaybeStructural`
  /// when the replacement was structurally equivalent. Consumed and
  /// cleared by `consumePendingStructuralRemap`. Empty when the most
  /// recent replacement was a `FullReplace` or there has been no
  /// replacement since the last consumption.
  std::unordered_map<Entity, Entity> pendingStructuralRemap_;
  std::optional<ParseDiagnostic> lastParseError_;
  std::vector<ParseDiagnostic> parseDiagnostics_;
  std::uint64_t parseDiagnosticsRevision_ = 0;
  /// Keep `sourceDeltas` for `takeUnmirroredSourceDeltas()`, or mark the list overflowed.
  void appendUnmirroredSourceDeltas(const std::vector<xml::XMLSourceDelta>& sourceDeltas);

  FlushResult lastFlushResult_;
  /// Flushed source deltas not yet taken by `takeUnmirroredSourceDeltas()`.
  std::vector<xml::XMLSourceDelta> unmirroredSourceDeltas_;
  /// Set when more than `kMaxUnmirroredSourceDeltas` accumulated and the list was dropped.
  bool unmirroredSourceDeltasOverflowed_ = false;
};

}  // namespace donner::editor
