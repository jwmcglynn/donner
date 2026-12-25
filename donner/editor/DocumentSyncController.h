#pragma once
/// @file

#include <limits>
#include <optional>
#include <string>
#include <vector>

#include "donner/base/ParseDiagnostic.h"
#include "donner/editor/AttributeWriteback.h"
#include "donner/editor/EditorApp.h"
#include "donner/editor/SourceDiagnostics.h"
#include "donner/editor/SourceEditIntent.h"
#include "donner/editor/TextEditor.h"

namespace donner::editor {

class SelectTool;

/// Owns source-pane debounce, parse-error markers, and XML-owned source view mirroring.
class DocumentSyncController {
public:
  /// Initialize source synchronization from the displayed source.
  /// @param initialSource Initial source text owned by the controller.
  explicit DocumentSyncController(std::string initialSource);

  /// Reset pending synchronization state after a document replacement.
  /// @param source Source text of the newly loaded document.
  void resetForLoadedDocument(const std::string& source);

  /// Refresh source diagnostics and editor markers from the application parse state.
  /// @param app Application containing the current document and diagnostics.
  /// @param textEditor Source editor receiving diagnostic markers.
  void syncParseErrorMarkers(EditorApp& app, TextEditor& textEditor);
  /// Diagnostics normalized for the current source buffer and parse revision.
  [[nodiscard]] const SourceDiagnosticSnapshot& sourceDiagnostics() const {
    return sourceDiagnostics_;
  }
  /**
   * Mirror XML-owned source deltas into the source pane.
   *
   * Use this when a canvas/DOM operation already mutated the XML document and returned
   * \ref xml::XMLSourceDelta records. The controller replays the deltas into \p textEditor with
   * source-change suppression and falls back to mirroring the document source if the delta sequence
   * cannot be applied precisely.
   *
   * @param app Editor app containing the source-backed document.
   * @param textEditor Source pane to update.
   * @param sourceDeltas Source deltas emitted by the XML document.
   * @return True if the source pane was updated from the deltas or fallback mirror.
   */
  bool mirrorSourceDeltas(EditorApp& app, TextEditor& textEditor,
                          const std::vector<xml::XMLSourceDelta>& sourceDeltas);

  /// Take the document's unmirrored source deltas. When too many accumulated to keep, mirror the
  /// whole source instead and return none.
  std::vector<xml::XMLSourceDelta> takeSourceDeltasOrMirrorWholeSource(EditorApp& app,
                                                                       TextEditor& textEditor);

  /// Observe source edits and dispatch eligible document updates through the debounce policy.
  /// @param app Application receiving source changes.
  /// @param textEditor Source editor containing the current text.
  /// @param deltaSeconds Elapsed frame time used by pending-edit timers.
  void handleTextEdits(EditorApp& app, TextEditor& textEditor, float deltaSeconds);
  /// Return the pending source-text sync wake interval, if a throttled edit is waiting.
  [[nodiscard]] std::optional<float> nextTextSyncWakeSeconds() const;

  /// Apply queued document-to-source changes when document access permits.
  /// @param app Application containing completed mutations.
  /// @param selectTool Selection tool whose element handles may need remapping.
  /// @param textEditor Source pane to synchronize.
  void applyPendingWritebacks(EditorApp& app, SelectTool& selectTool, TextEditor& textEditor);
  /// True when `applyPendingWritebacks` still has queued work. Writebacks accumulate while the
  /// render worker owns the document and are drained by the first frame that finds it idle - so a
  /// frame that skips the document-sync stage while this holds would strand them until the next
  /// user input.
  [[nodiscard]] bool hasPendingWritebacks() const {
    return !pendingTransformWritebacks_.empty() || !pendingElementRemoveWritebacks_.empty() ||
           hasPendingSourceTextSync();
  }

  /// True while text typed in the source pane is held back by the typing throttle and has not
  /// been dispatched to the document yet.
  [[nodiscard]] bool hasPendingSourceTextSync() const {
    return !pendingSourceEditIntents_.empty() || textChangePending_;
  }

  /// True while the pane holds text that the document refused at a limit.
  [[nodiscard]] bool hasRefusedSourceText() const { return sourceTextRefused_; }

private:
  /// Apply the text of the source pane to the document.
  /// @param app Application that holds the document.
  /// @param newSource All of the text in the pane.
  void dispatchTextChange(EditorApp& app, std::string_view newSource);

  /// Replace the text in the pane with the source of the document.
  /// @param app Application that holds the document.
  /// @param textEditor Source pane to synchronize.
  /// @return False if there is no document with a source.
  bool mirrorWholeSource(EditorApp& app, TextEditor& textEditor);

  /// Clear the error of a refused change once the pane holds the source of the document again.
  /// @param app Application that holds the document.
  /// @param textEditor Source pane.
  void forgetRefusedTextIfReplaced(EditorApp& app, const TextEditor& textEditor);

  std::string previousSourceText_;
  std::optional<std::string> lastWritebackSourceText_;
  /// Pending transform writebacks that haven't been reflected in the source
  /// pane yet. Source-backed documents route these through XML DOM mutation;
  /// source-less fallbacks still use legacy text patches.
  std::vector<EditorApp::CompletedTransformWriteback> pendingTransformWritebacks_;
  std::vector<EditorApp::CompletedElementRemoveWriteback> pendingElementRemoveWritebacks_;
  std::vector<SourceEditIntent> pendingSourceEditIntents_;

  SourceDiagnosticSnapshot sourceDiagnostics_;
  std::uint64_t lastSyncedDiagnosticsRevision_ = std::numeric_limits<std::uint64_t>::max();

  /// The pane holds text that the document refused at a limit; `previousSourceText_` is the source
  /// of the document.
  bool sourceTextRefused_ = false;
  bool textChangePending_ = false;
  bool textDispatchThrottled_ = false;
  /// Continue dispatching each keystroke through a stylesheet edit burst, even if an
  /// intermediate CSS value is incomplete and cannot currently resolve to a style rule.
  bool stylesheetEditBurst_ = false;
  float textChangeIdleTimer_ = 0.0f;
};

}  // namespace donner::editor
