#include "donner/editor/DocumentSyncController.h"

#include <algorithm>
#include <iterator>
#include <optional>
#include <string_view>
#include <utility>
#include <vector>

#include "donner/base/xml/XMLTokenizer.h"
#include "donner/css/CSS.h"
#include "donner/css/Declaration.h"
#include "donner/editor/SelectTool.h"
#include "donner/editor/SourceSync.h"
#include "donner/editor/TextPatch.h"
#include "donner/editor/TransformSyntaxPreserving.h"
#include "donner/svg/internal/TransientTransform.h"

namespace donner::editor {

namespace {

constexpr float kTextChangeDebounceSeconds = 0.15f;

// Classify the source buffer rather than parsed CSS rules: an author may be creating a new rule
// or pausing in an incomplete declaration, and those states still need immediate dispatch on the
// next keystroke. XMLTokenizer recovers from incomplete markup and ignores comment text that
// merely resembles a <style> tag. This path reads only the editor's text buffer, never the DOM
// while the render worker may own it.
bool IsCursorInStylesheetText(std::string_view source, std::size_t cursorOffset) {
  bool inStyle = false;
  bool inTag = false;
  bool closingTag = false;
  bool styleTag = false;
  const std::string_view prefix = source.substr(0, std::min(cursorOffset, source.size()));
  xml::Tokenize(prefix, [&](const xml::XMLToken& token) {
    switch (token.type) {
      case xml::XMLTokenType::TagOpen:
        inTag = true;
        closingTag = token.text(prefix).starts_with("</");
        styleTag = false;
        break;
      case xml::XMLTokenType::TagName:
        if (inTag) {
          std::string_view name = token.text(prefix);
          if (const std::size_t colon = name.rfind(':'); colon != std::string_view::npos) {
            name.remove_prefix(colon + 1);
          }
          styleTag = name == "style";
        }
        break;
      case xml::XMLTokenType::TagClose:
        if (inTag && styleTag) {
          inStyle = !closingTag;
        }
        inTag = false;
        break;
      case xml::XMLTokenType::TagSelfClose: inTag = false; break;
      default: break;
    }
  });
  return inStyle && !inTag;
}

struct SourceMirrorEdit {
  std::size_t offset = 0;
  std::size_t removedLength = 0;
  std::string_view replacement;
};

enum class OffsetMappingBias {
  BeforeReplacement,
  AfterReplacement,
};

std::optional<SourceMirrorEdit> BuildSingleSourceMirrorEdit(std::string_view oldSource,
                                                            std::string_view newSource) {
  if (oldSource == newSource) {
    return std::nullopt;
  }

  std::size_t prefixLength = 0;
  const std::size_t commonLimit = std::min(oldSource.size(), newSource.size());
  while (prefixLength < commonLimit && oldSource[prefixLength] == newSource[prefixLength]) {
    ++prefixLength;
  }

  std::size_t suffixLength = 0;
  while (suffixLength < oldSource.size() - prefixLength &&
         suffixLength < newSource.size() - prefixLength &&
         oldSource[oldSource.size() - suffixLength - 1] ==
             newSource[newSource.size() - suffixLength - 1]) {
    ++suffixLength;
  }

  return SourceMirrorEdit{
      .offset = prefixLength,
      .removedLength = oldSource.size() - prefixLength - suffixLength,
      .replacement = newSource.substr(prefixLength, newSource.size() - prefixLength - suffixLength),
  };
}

std::optional<std::size_t> MapOffsetThroughSourceMirrorEdit(std::size_t offset,
                                                            const SourceMirrorEdit& edit,
                                                            OffsetMappingBias bias) {
  const std::size_t editEnd = edit.offset + edit.removedLength;
  if (editEnd < edit.offset) {
    return std::nullopt;
  }

  if (offset < edit.offset) {
    return offset;
  }

  if (offset > editEnd) {
    return offset - edit.removedLength + edit.replacement.size();
  }

  if (offset == edit.offset && bias == OffsetMappingBias::BeforeReplacement) {
    return edit.offset;
  }

  return edit.offset + edit.replacement.size();
}

bool SourceRangeConflictsWithMirrorEdit(std::size_t offset, std::size_t length,
                                        const SourceMirrorEdit& edit) {
  const std::size_t end = offset + length;
  const std::size_t editEnd = edit.offset + edit.removedLength;
  if (end < offset || editEnd < edit.offset) {
    return true;
  }

  if (length == 0) {
    return offset > edit.offset && offset < editEnd;
  }

  if (edit.removedLength == 0) {
    return offset <= edit.offset && edit.offset < end;
  }

  return offset < editEnd && edit.offset < end;
}

std::optional<std::size_t> MapOffsetByFollowingContext(std::string_view oldSource,
                                                       std::string_view newSource,
                                                       std::size_t offset) {
  if (offset >= oldSource.size()) {
    return std::nullopt;
  }

  constexpr std::size_t kMaxContextLength = 64;
  const std::size_t maxContextLength = std::min(kMaxContextLength, oldSource.size() - offset);
  for (std::size_t contextLength = 1; contextLength <= maxContextLength; ++contextLength) {
    const std::string_view context = oldSource.substr(offset, contextLength);
    const std::size_t firstMatch = newSource.find(context);
    if (firstMatch == std::string_view::npos) {
      continue;
    }

    if (newSource.find(context, firstMatch + 1) == std::string_view::npos) {
      return firstMatch;
    }
  }

  return std::nullopt;
}

std::optional<std::size_t> FindSvgRootCloseTag(std::string_view source) {
  const std::size_t closeOffset = source.rfind("</svg>");
  if (closeOffset == std::string_view::npos) {
    return std::nullopt;
  }
  return closeOffset;
}

bool LooksLikeElementInsertion(std::string_view replacement) {
  const std::size_t firstNonWhitespace = replacement.find_first_not_of(" \t\r\n");
  if (firstNonWhitespace == std::string_view::npos ||
      firstNonWhitespace + 1u >= replacement.size()) {
    return false;
  }

  return replacement[firstNonWhitespace] == '<' && replacement[firstNonWhitespace + 1u] != '/' &&
         replacement[firstNonWhitespace + 1u] != '!' && replacement[firstNonWhitespace + 1u] != '?';
}

std::optional<std::size_t> RemapRootChildInsertionToCurrentCloseTag(
    std::string_view baselineSource, std::string_view workingText, const xml::XMLSourceDelta& delta,
    std::string_view replacement, std::size_t mappedOffset) {
  if (delta.removedLength != 0 || !LooksLikeElementInsertion(replacement)) {
    return std::nullopt;
  }

  const std::optional<std::size_t> baselineCloseOffset = FindSvgRootCloseTag(baselineSource);
  const std::optional<std::size_t> workingCloseOffset = FindSvgRootCloseTag(workingText);
  if (!baselineCloseOffset.has_value() || !workingCloseOffset.has_value() ||
      delta.offset != *baselineCloseOffset || mappedOffset <= *workingCloseOffset) {
    return std::nullopt;
  }

  return *workingCloseOffset;
}

std::string CanonicalizeForTextEditor(std::string_view source) {
  std::string result(source);
  if (!result.empty() && result.back() == '\n') {
    result.pop_back();
  }
  return result;
}

void MarkMirroredDocumentSource(EditorApp& app, std::string_view source,
                                std::string* previousSourceText,
                                std::optional<std::string>* lastWritebackSourceText) {
  previousSourceText->assign(source);
  *lastWritebackSourceText = *previousSourceText;
  app.syncDirtyFromSource(source);
}

bool MirrorDocumentSourceIntoTextEditor(EditorApp& app, TextEditor& textEditor,
                                        std::string* previousSourceText,
                                        std::optional<std::string>* lastWritebackSourceText) {
  if (!app.hasDocument() || !app.document().document().hasSourceStore()) {
    return false;
  }

  std::string source = CanonicalizeForTextEditor(app.document().document().source());
  const std::string currentText = textEditor.getText();
  if (currentText != source) {
    if (std::optional<SourceMirrorEdit> edit = BuildSingleSourceMirrorEdit(currentText, source)) {
      textEditor.applyExternalSourceEdit(edit->offset, edit->removedLength, edit->replacement);
    }

    if (textEditor.getText() != source) {
      textEditor.setText(source, /*preserveScroll=*/true);
      textEditor.resetTextChanged();
    }
  }
  MarkMirroredDocumentSource(app, source, previousSourceText, lastWritebackSourceText);
  return true;
}

/// Whether \p delta lies in a source of \p sizeBefore bytes, and its replacement in one of
/// \p sizeAfter bytes.
bool DeltaIsInRange(const xml::XMLSourceDelta& delta, std::size_t sizeBefore,
                    std::size_t sizeAfter) {
  return delta.offset <= sizeBefore && delta.removedLength <= sizeBefore - delta.offset &&
         delta.offset <= sizeAfter && delta.insertedLength <= sizeAfter - delta.offset;
}

struct MappedSourceDelta {
  std::size_t offset = 0;
  std::size_t removedLength = 0;
};

/// Where \p delta, a change of \p baselineSource, goes in \p workingText, which has local edits.
/// Returns nullopt if a local edit is in the way.
std::optional<MappedSourceDelta> MapDeltaIntoWorkingText(std::string_view baselineSource,
                                                         std::string_view workingText,
                                                         const xml::XMLSourceDelta& delta,
                                                         std::string_view replacement) {
  MappedSourceDelta mapped{.offset = delta.offset, .removedLength = delta.removedLength};
  if (const std::optional<SourceMirrorEdit> edit =
          BuildSingleSourceMirrorEdit(baselineSource, workingText)) {
    if (SourceRangeConflictsWithMirrorEdit(delta.offset, delta.removedLength, *edit)) {
      const std::optional<std::size_t> contextOffset =
          delta.removedLength == 0
              ? MapOffsetByFollowingContext(baselineSource, workingText, delta.offset)
              : std::nullopt;
      if (!contextOffset.has_value()) {
        return std::nullopt;
      }
      mapped = MappedSourceDelta{.offset = *contextOffset, .removedLength = 0};
    } else {
      const std::optional<std::size_t> mappedStart = MapOffsetThroughSourceMirrorEdit(
          delta.offset, *edit, OffsetMappingBias::AfterReplacement);
      const std::optional<std::size_t> mappedEnd = MapOffsetThroughSourceMirrorEdit(
          delta.offset + delta.removedLength, *edit, OffsetMappingBias::AfterReplacement);
      if (!mappedStart.has_value() || !mappedEnd.has_value() || *mappedEnd < *mappedStart) {
        return std::nullopt;
      }
      mapped =
          MappedSourceDelta{.offset = *mappedStart, .removedLength = *mappedEnd - *mappedStart};
    }
    mapped.offset = RemapRootChildInsertionToCurrentCloseTag(baselineSource, workingText, delta,
                                                             replacement, mapped.offset)
                        .value_or(mapped.offset);
  }

  if (mapped.offset > workingText.size() ||
      mapped.removedLength > workingText.size() - mapped.offset) {
    return std::nullopt;
  }
  return mapped;
}

bool ApplyXMLSourceDeltasIntoTextEditor(EditorApp& app, TextEditor& textEditor,
                                        const std::vector<xml::XMLSourceDelta>& sourceDeltas,
                                        bool sourceTextRefused, std::string* previousSourceText,
                                        std::optional<std::string>* lastWritebackSourceText) {
  if (!app.hasDocument() || !app.document().document().hasSourceStore() || sourceDeltas.empty()) {
    return false;
  }

  const std::string source = CanonicalizeForTextEditor(app.document().document().source());
  std::string baselineSource = *previousSourceText;
  std::string workingText = textEditor.getText();
  for (const xml::XMLSourceDelta& delta : sourceDeltas) {
    if (!DeltaIsInRange(delta, baselineSource.size(), source.size())) {
      return MirrorDocumentSourceIntoTextEditor(app, textEditor, previousSourceText,
                                                lastWritebackSourceText);
    }

    const std::string_view replacement =
        std::string_view(source).substr(delta.offset, delta.insertedLength);
    const std::optional<MappedSourceDelta> mapped =
        MapDeltaIntoWorkingText(baselineSource, workingText, delta, replacement);
    if (!mapped.has_value()) {
      return MirrorDocumentSourceIntoTextEditor(app, textEditor, previousSourceText,
                                                lastWritebackSourceText);
    }

    textEditor.applyExternalSourceEdit(mapped->offset, mapped->removedLength, replacement);
    workingText.replace(mapped->offset, mapped->removedLength, replacement.data(),
                        replacement.size());
    baselineSource.replace(delta.offset, delta.removedLength, replacement.data(),
                           replacement.size());
  }

  if (baselineSource != source) {
    return MirrorDocumentSourceIntoTextEditor(app, textEditor, previousSourceText,
                                              lastWritebackSourceText);
  }

  if (workingText != source && sourceTextRefused) {
    // The document cannot hold the text in the pane. Keep both; the next change is compared with
    // the source of the document.
    MarkMirroredDocumentSource(app, source, previousSourceText, lastWritebackSourceText);
    app.syncDirtyFromSource(workingText);
    return true;
  }

  if (workingText != source) {
    QueueSourceWritebackReparse(app, workingText, previousSourceText, lastWritebackSourceText);
    return true;
  }

  MarkMirroredDocumentSource(app, source, previousSourceText, lastWritebackSourceText);
  return true;
}

}  // namespace

DocumentSyncController::DocumentSyncController(std::string initialSource)
    : previousSourceText_(std::move(initialSource)) {}

void DocumentSyncController::resetForLoadedDocument(const std::string& source) {
  previousSourceText_ = source;
  lastWritebackSourceText_.reset();
  pendingTransformWritebacks_.clear();
  pendingElementRemoveWritebacks_.clear();
  pendingSourceEditIntents_.clear();
  sourceDiagnostics_ = {};
  lastSyncedDiagnosticsRevision_ = std::numeric_limits<std::uint64_t>::max();
  sourceTextRefused_ = false;
  textChangePending_ = false;
  textDispatchThrottled_ = false;
  stylesheetEditBurst_ = false;
  textChangeIdleTimer_ = 0.0f;
}

void DocumentSyncController::syncParseErrorMarkers(EditorApp& app, TextEditor& textEditor) {
  const std::uint64_t revision = app.document().parseDiagnosticsRevision();
  if (revision == lastSyncedDiagnosticsRevision_) {
    return;
  }

  sourceDiagnostics_ = BuildSourceDiagnosticSnapshot(app.document().parseDiagnostics(),
                                                     textEditor.getText(), revision);
  lastSyncedDiagnosticsRevision_ = revision;
  textEditor.setSourceDiagnostics(sourceDiagnostics_.diagnostics);

  TextEditor::ErrorMarkers markers;
  for (const SourceDiagnostic& diagnostic : sourceDiagnostics_.diagnostics) {
    if (diagnostic.severity != DiagnosticSeverity::Error) {
      continue;
    }

    std::string& message = markers[static_cast<int>(diagnostic.line)];
    if (!message.empty()) {
      message += '\n';
    }
    message += diagnostic.message;
  }
  textEditor.setErrorMarkers(markers);
}

bool DocumentSyncController::mirrorSourceDeltas(
    EditorApp& app, TextEditor& textEditor, const std::vector<xml::XMLSourceDelta>& sourceDeltas) {
  const bool mirrored =
      ApplyXMLSourceDeltasIntoTextEditor(app, textEditor, sourceDeltas, sourceTextRefused_,
                                         &previousSourceText_, &lastWritebackSourceText_);
  if (mirrored) {
    forgetRefusedTextIfReplaced(app, textEditor);
  }
  return mirrored;
}

bool DocumentSyncController::mirrorWholeSource(EditorApp& app, TextEditor& textEditor) {
  const bool mirrored = MirrorDocumentSourceIntoTextEditor(app, textEditor, &previousSourceText_,
                                                           &lastWritebackSourceText_);
  if (mirrored) {
    forgetRefusedTextIfReplaced(app, textEditor);
  }
  return mirrored;
}

void DocumentSyncController::forgetRefusedTextIfReplaced(EditorApp& app,
                                                         const TextEditor& textEditor) {
  if (sourceTextRefused_ && textEditor.getText() == previousSourceText_) {
    sourceTextRefused_ = false;
    app.document().discardRefusedEditDiagnostic();
  }
}

void DocumentSyncController::dispatchTextChange(EditorApp& app, std::string_view newSource) {
  const bool wasRefused = sourceTextRefused_;
  std::vector<SourceEditIntent> intents = std::exchange(pendingSourceEditIntents_, {});
  if (wasRefused) {
    // The pane also holds edits that the document refused, so the intents do not fit its source.
    intents.clear();
    if (const auto edit = BuildSingleSourceMirrorEdit(previousSourceText_, newSource)) {
      intents.push_back(SourceEditIntent{.offset = edit->offset,
                                         .removedLength = edit->removedLength,
                                         .replacement = std::string(edit->replacement)});
    }
  }

  const DispatchSourceTextChangeResult result =
      intents.empty() ? DispatchSourceTextChange(app, newSource, &previousSourceText_,
                                                 &lastWritebackSourceText_)
                      : DispatchSourceEditIntents(app, intents, newSource, &previousSourceText_,
                                                  &lastWritebackSourceText_);
  sourceTextRefused_ = result.refusedAtLimit;
  if (wasRefused && !result.refusedAtLimit && !result.dispatchedMutation) {
    app.document().discardRefusedEditDiagnostic();
  }
}

void DocumentSyncController::handleTextEdits(EditorApp& app, TextEditor& textEditor,
                                             float deltaSeconds) {
  if (textEditor.isTextChanged()) {
    const std::string newSource = textEditor.getText();
    std::vector<SourceEditIntent> editIntents = textEditor.takePendingSourceEditIntents();
    const std::size_t cursorOffset =
        textEditor.getByteOffsetAtCoordinates(textEditor.getCursorPosition());
    // The cursor stays in the same stylesheet through a typing burst. Tokenize again only
    // after the idle boundary, including when the user resumes an incomplete CSS rule.
    const bool stylesheetEdit =
        stylesheetEditBurst_ || IsCursorInStylesheetText(newSource, cursorOffset);
    pendingSourceEditIntents_.insert(pendingSourceEditIntents_.end(),
                                     std::make_move_iterator(editIntents.begin()),
                                     std::make_move_iterator(editIntents.end()));
    app.syncDirtyFromSource(newSource);
    textEditor.resetTextChanged();

    if (!textDispatchThrottled_ || stylesheetEditBurst_ || stylesheetEdit) {
      dispatchTextChange(app, newSource);
      textDispatchThrottled_ = true;
      textChangePending_ = false;
      stylesheetEditBurst_ = stylesheetEditBurst_ || stylesheetEdit;
    } else {
      textChangePending_ = true;
    }
    textChangeIdleTimer_ = 0.0f;
  } else if (textDispatchThrottled_) {
    textChangeIdleTimer_ += deltaSeconds;
    if (textChangeIdleTimer_ >= kTextChangeDebounceSeconds) {
      if (textChangePending_) {
        const std::string newSource = textEditor.getText();
        app.syncDirtyFromSource(newSource);
        dispatchTextChange(app, newSource);
        textChangePending_ = false;
      }
      textDispatchThrottled_ = false;
      stylesheetEditBurst_ = false;
      textChangeIdleTimer_ = 0.0f;
    }
  }
}

std::optional<float> DocumentSyncController::nextTextSyncWakeSeconds() const {
  if (!textDispatchThrottled_) {
    return std::nullopt;
  }

  return std::max(0.0f, kTextChangeDebounceSeconds - textChangeIdleTimer_);
}

std::vector<xml::XMLSourceDelta> DocumentSyncController::takeSourceDeltasOrMirrorWholeSource(
    EditorApp& app, TextEditor& textEditor) {
  std::optional<std::vector<xml::XMLSourceDelta>> sourceDeltas =
      app.document().takeUnmirroredSourceDeltas();
  if (sourceDeltas.has_value()) {
    return std::move(*sourceDeltas);
  }

  // Too many deltas accumulated to keep; the whole source replaces them.
  (void)mirrorWholeSource(app, textEditor);
  return {};
}

std::string MergeCssTransformIntoStyle(const std::optional<RcString>& baseStyle,
                                       const Transform2d& parentFromEntity,
                                       bool important = false) {
  std::string update =
      "transform: " + std::string(serializeTransformForCssStyle(parentFromEntity));
  if (important) {
    update += " !important";
  }
  const std::vector<css::Declaration> updateDeclarations = css::CSS::ParseStyleAttribute(update);
  const std::vector<css::Declaration> existingDeclarations = css::CSS::ParseStyleAttribute(
      baseStyle.has_value() ? std::string_view(*baseStyle) : std::string_view());
  return css::mergeStyleDeclarations(existingDeclarations, updateDeclarations);
}

xml::ApplySourceEditResult ApplyInlineStyleTransformWriteback(
    svg::SVGDocument& document, const svg::SVGElement& element,
    const EditorApp::CompletedTransformWriteback& writeback) {
  if (writeback.restoreSourceStyleAttributeValue) {
    return writeback.sourceStyleAttributeValue.has_value()
               ? document.setElementAttribute(element, "style",
                                              *writeback.sourceStyleAttributeValue)
               : document.removeElementAttribute(element, "style");
  }
  std::optional<RcString> baseStyle = element.getAttribute("style");
  if (!baseStyle.has_value()) {
    baseStyle = writeback.sourceStyleAttributeValue;
  }
  return document.setElementAttribute(
      element, "style",
      MergeCssTransformIntoStyle(baseStyle, writeback.transform,
                                 writeback.writesImportantInlineStyle));
}

xml::ApplySourceEditResult ApplySingleTransformWriteback(
    svg::SVGDocument& document, const svg::SVGElement& element,
    const EditorApp::CompletedTransformWriteback& writeback) {
  svg::internal::ClearTransientElementTransform(element);
  if (writeback.writesToInlineStyle) {
    return ApplyInlineStyleTransformWriteback(document, element, writeback);
  }
  if (writeback.restoreSourceTransformAttributeValue) {
    return writeback.sourceTransformAttributeValue.has_value()
               ? document.setElementAttribute(element, "transform",
                                              *writeback.sourceTransformAttributeValue)
               : document.removeElementAttribute(element, "transform");
  }
  const RcString serialized =
      serializeTransformForWriteback(writeback.sourceTransformAttributeValue, writeback.transform);
  return std::string_view(serialized).empty()
             ? document.removeElementAttribute(element, "transform")
             : document.setElementAttribute(element, "transform", serialized);
}

std::optional<TextPatch> BuildTransformWritebackPatch(
    std::string_view source, const EditorApp::CompletedTransformWriteback& writeback) {
  if (writeback.writesToInlineStyle) {
    if (writeback.restoreSourceStyleAttributeValue) {
      return writeback.sourceStyleAttributeValue.has_value()
                 ? buildAttributeWriteback(source, writeback.target, "style",
                                           std::string_view(*writeback.sourceStyleAttributeValue))
                 : buildAttributeRemoveWriteback(source, writeback.target, "style");
    }
    const std::string merged =
        MergeCssTransformIntoStyle(writeback.sourceStyleAttributeValue, writeback.transform,
                                   writeback.writesImportantInlineStyle);
    return buildAttributeWriteback(source, writeback.target, "style", merged);
  }
  if (writeback.restoreSourceTransformAttributeValue) {
    return writeback.sourceTransformAttributeValue.has_value()
               ? buildAttributeWriteback(source, writeback.target, "transform",
                                         std::string_view(*writeback.sourceTransformAttributeValue))
               : buildAttributeRemoveWriteback(source, writeback.target, "transform");
  }
  const RcString serialized =
      serializeTransformForWriteback(writeback.sourceTransformAttributeValue, writeback.transform);
  return std::string_view(serialized).empty()
             ? buildAttributeRemoveWriteback(source, writeback.target, "transform")
             : buildAttributeWriteback(source, writeback.target, "transform",
                                       std::string_view(serialized));
}

void DocumentSyncController::applyPendingWritebacks(EditorApp& app, SelectTool& selectTool,
                                                    TextEditor& textEditor) {
  const AsyncSVGDocument::FlushResult& lastFlush = app.document().lastFlushResult();
  // Take every delta flushed since the last mirror, not only the latest flush's: tools flush their
  // own edits, and any later flush (even a no-op) resets lastFlushResult() before this runs.
  const std::vector<xml::XMLSourceDelta> sourceDeltas =
      takeSourceDeltasOrMirrorWholeSource(app, textEditor);
  bool handledSourceDeltas = false;
  if (lastFlush.replacedDocument && lastFlush.preserveUndoOnReparse && app.hasDocument() &&
      !app.document().lastParseError().has_value()) {
    (void)mirrorWholeSource(app, textEditor);
  }

  if (auto completed = selectTool.consumeCompletedDragWriteback(); completed.has_value()) {
    pendingTransformWritebacks_.push_back(EditorApp::CompletedTransformWriteback{
        .target = std::move(completed->target),
        .transform = completed->transform,
        .sourceTransformAttributeValue = std::move(completed->sourceTransformAttributeValue),
        .writesToInlineStyle = completed->writesToInlineStyle,
        .writesImportantInlineStyle = completed->writesImportantInlineStyle,
        .sourceStyleAttributeValue = std::move(completed->sourceStyleAttributeValue),
    });
    for (auto& extra : completed->extras) {
      pendingTransformWritebacks_.push_back(EditorApp::CompletedTransformWriteback{
          .target = std::move(extra.target),
          .transform = extra.transform,
          .sourceTransformAttributeValue = std::move(extra.sourceTransformAttributeValue),
          .writesToInlineStyle = extra.writesToInlineStyle,
          .writesImportantInlineStyle = extra.writesImportantInlineStyle,
          .sourceStyleAttributeValue = std::move(extra.sourceStyleAttributeValue),
      });
    }
  }
  for (auto& completed : app.consumeTransformWritebacks()) {
    pendingTransformWritebacks_.push_back(std::move(completed));
  }

  auto completedRemovals = app.consumeElementRemoveWritebacks();
  for (auto& writeback : completedRemovals) {
    pendingElementRemoveWritebacks_.push_back(std::move(writeback));
  }

  if (!pendingElementRemoveWritebacks_.empty()) {
    handledSourceDeltas = true;
    if (mirrorSourceDeltas(app, textEditor, sourceDeltas) || mirrorWholeSource(app, textEditor)) {
      pendingElementRemoveWritebacks_.clear();
    } else {
      std::string source = textEditor.getText();
      bool changed = false;
      for (const auto& pendingRemove : pendingElementRemoveWritebacks_) {
        auto patch = buildElementRemoveWriteback(source, pendingRemove.target);
        if (!patch.has_value()) {
          continue;
        }

        applyPatches(source, {{*patch}});
        changed = true;
      }

      pendingElementRemoveWritebacks_.clear();
      if (changed) {
        textEditor.setText(source, /*preserveScroll=*/true);
        QueueSourceWritebackReparse(app, source, &previousSourceText_, &lastWritebackSourceText_);
      }
    }
  }

  if (!handledSourceDeltas && !sourceDeltas.empty()) {
    if (!mirrorSourceDeltas(app, textEditor, sourceDeltas)) {
      (void)mirrorWholeSource(app, textEditor);
    }
  }

  if (pendingTransformWritebacks_.empty()) {
    return;
  }

  if (app.hasDocument() && app.document().document().hasSourceStore()) {
    svg::SVGDocument& document = app.document().document();
    // Text that the document refused stays in the pane, as long as nothing has to go there.
    bool mirroredSourceDeltas = sourceTextRefused_;
    for (const auto& writeback : pendingTransformWritebacks_) {
      std::optional<svg::SVGElement> element =
          resolveAttributeWritebackTarget(document, writeback.target);
      if (!element.has_value()) {
        continue;
      }

      const xml::ApplySourceEditResult result =
          ApplySingleTransformWriteback(document, *element, writeback);
      mirroredSourceDeltas =
          mirrorSourceDeltas(app, textEditor, result.sourceDeltas) || mirroredSourceDeltas;
    }

    pendingTransformWritebacks_.clear();
    if (!mirroredSourceDeltas) {
      (void)mirrorWholeSource(app, textEditor);
    }
    return;
  }

  std::string source = textEditor.getText();
  std::vector<TextPatch> patches;
  patches.reserve(pendingTransformWritebacks_.size());
  for (const auto& writeback : pendingTransformWritebacks_) {
    if (std::optional<TextPatch> patch = BuildTransformWritebackPatch(source, writeback);
        patch.has_value()) {
      patches.push_back(*std::move(patch));
    }
  }
  pendingTransformWritebacks_.clear();
  if (patches.empty()) {
    return;
  }

  applyPatches(source, patches);
  textEditor.setText(source, /*preserveScroll=*/true);
  QueueSourceWritebackReparse(app, source, &previousSourceText_, &lastWritebackSourceText_);
}

}  // namespace donner::editor
