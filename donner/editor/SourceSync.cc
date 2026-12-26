#include "donner/editor/SourceSync.h"

#include <algorithm>
#include <limits>
#include <optional>
#include <string>
#include <utility>
#include <vector>

#include "donner/base/FileOffset.h"
#include "donner/base/ParseResult.h"
#include "donner/base/ParseWarningSink.h"
#include "donner/base/xml/XMLParser.h"
#include "donner/editor/AttributeWriteback.h"
#include "donner/editor/EditorCommand.h"
#include "donner/editor/EditorParseOptions.h"
#include "donner/svg/parser/SVGParser.h"

namespace donner::editor {

namespace {

struct SourceTextEdit {
  std::size_t offset = 0;
  std::size_t removedLength = 0;
  std::string_view replacement;
};

struct StructuredApplyResult {
  bool applied = false;
  bool refusedAtLimit = false;
  bool needsDocumentReplace = false;
  bool recoveryBlocked = false;
  bool preserveUndoOnRecovery = false;
};

struct SelectionRemapTarget {
  svg::SVGElement element;
  AttributeWritebackTarget writebackTarget;
};

std::vector<SelectionRemapTarget> CaptureSelectionRemapTargets(const EditorApp& app) {
  std::vector<SelectionRemapTarget> targets;
  targets.reserve(app.selectedElements().size());
  for (const svg::SVGElement& element : app.selectedElements()) {
    if (std::optional<AttributeWritebackTarget> target = captureAttributeWritebackTarget(element);
        target.has_value()) {
      targets.push_back(SelectionRemapTarget{
          .element = element,
          .writebackTarget = std::move(*target),
      });
    }
  }

  return targets;
}

bool DocumentContainsElement(svg::SVGDocument& document, const svg::SVGElement& target) {
  return document.withReadAccess([&document, &target](svg::DocumentReadAccess&) {
    std::vector<svg::SVGElement> stack;
    stack.push_back(document.svgElement());
    while (!stack.empty()) {
      svg::SVGElement current = stack.back();
      stack.pop_back();
      if (current == target) {
        return true;
      }

      for (std::optional<svg::SVGElement> child = current.firstChild(); child.has_value();
           child = child->nextSibling()) {
        stack.push_back(*child);
      }
    }

    return false;
  });
}

std::optional<svg::SVGElement> ResolveSelectionTargetById(svg::SVGDocument& document,
                                                          const AttributeWritebackTarget& target) {
  return document.withReadAccess(
      [&document, &target](svg::DocumentReadAccess&) -> std::optional<svg::SVGElement> {
        if (!target.elementId.has_value() || target.elementPath.empty()) {
          return std::nullopt;
        }

        const auto targetTagName = target.elementPath.back().qualifiedName;
        std::vector<svg::SVGElement> stack;
        stack.push_back(document.svgElement());
        while (!stack.empty()) {
          svg::SVGElement current = stack.back();
          stack.pop_back();
          if (current.tagName() == targetTagName && current.id() == *target.elementId) {
            return current;
          }

          for (std::optional<svg::SVGElement> child = current.firstChild(); child.has_value();
               child = child->nextSibling()) {
            stack.push_back(*child);
          }
        }

        return std::nullopt;
      });
}

void RemapSelectionAfterStructuredSourceEdit(EditorApp& app,
                                             const std::vector<SelectionRemapTarget>& targets) {
  if (targets.empty() && app.selectedElements().empty()) {
    return;
  }

  std::vector<svg::SVGElement> remappedSelection;
  remappedSelection.reserve(targets.size());
  for (const SelectionRemapTarget& target : targets) {
    svg::SVGDocument& document = app.document().document();
    if (DocumentContainsElement(document, target.element)) {
      remappedSelection.push_back(target.element);
      continue;
    }

    std::optional<svg::SVGElement> element;
    if (target.writebackTarget.elementId.has_value()) {
      element = ResolveSelectionTargetById(document, target.writebackTarget);
    } else {
      element = resolveAttributeWritebackTarget(document, target.writebackTarget);
    }

    if (element.has_value()) {
      remappedSelection.push_back(*element);
    }
  }

  app.setSelection(std::move(remappedSelection));
}

std::optional<SourceTextEdit> BuildSingleSourceTextEdit(std::string_view oldSource,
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

  return SourceTextEdit{
      .offset = prefixLength,
      .removedLength = oldSource.size() - prefixLength - suffixLength,
      .replacement = newSource.substr(prefixLength, newSource.size() - prefixLength - suffixLength),
  };
}

std::optional<std::string> ApplySourceTextEdit(std::string_view source,
                                               const SourceEditIntent& intent) {
  if (intent.offset > source.size() || intent.removedLength > source.size() - intent.offset) {
    return std::nullopt;
  }

  std::string result(source);
  result.replace(intent.offset, intent.removedLength, intent.replacement);
  return result;
}

/// Default editor recovery must not broaden a source document's recorded parser policy or limits.
bool CanRecoverWithEditorParser(const std::optional<xml::XMLParser::Options>& sourceOptions) {
  const auto editorOptions = EditorParseOptions();
  xml::XMLParser::Options expected;
  expected.parseComments = true;
  expected.parseCustomEntities = true;
  expected.parseProcessingInstructions = true;
  expected.maximumInputSize = editorOptions.maximumInputSize;
  expected.maxElements = editorOptions.maximumTreeNodes;
  expected.maxNestingDepth = static_cast<int>(std::min(
      editorOptions.maximumTreeDepth, static_cast<std::size_t>(std::numeric_limits<int>::max())));
  return sourceOptions == expected;
}

/// Record document recovery only when the editor can preserve the admitted source policy.
StructuredApplyResult SourceEditRecoveryResult(svg::SVGDocument& document,
                                               xml::ReparseScope scope) {
  if (scope != xml::ReparseScope::Document) {
    return StructuredApplyResult{.applied = true};
  }
  return document.withReadAccess([&](svg::DocumentReadAccess&) {
    const auto sourceOptions = xml::XMLParser::SourceOptions(document.xmlDocument());
    return StructuredApplyResult{.applied = true,
                                 .needsDocumentReplace = true,
                                 .recoveryBlocked = !CanRecoverWithEditorParser(sourceOptions),
                                 .preserveUndoOnRecovery = true};
  });
}

/// Keep the last valid projection when a default editor parse would broaden the original policy.
bool QueueEditorSourceRecovery(EditorApp& app, std::string_view source, bool preserveUndo = true) {
  if (app.hasDocument() && !app.document().usesEditorParserForSourceRecovery()) {
    return false;
  }
  if (app.hasDocument() && !app.document().document().withReadAccess([&](svg::DocumentReadAccess&) {
        return CanRecoverWithEditorParser(
            xml::XMLParser::SourceOptions(app.document().document().xmlDocument()));
      })) {
    return false;
  }
  auto command = EditorCommand::ReplaceDocumentCommand(std::string(source), preserveUndo);
  if (app.hasDocument()) {
    command.sourceRecoveryState = app.document().sourceRecoveryState();
    if (!command.sourceRecoveryState) {
      return false;
    }
  }
  app.applyMutation(std::move(command));
  return true;
}

StructuredApplyResult TryApplyStructuredSourceEdit(EditorApp& app, std::string_view previousSource,
                                                   const SourceTextEdit& edit) {
  if (!app.structuredEditingEnabled() || !app.hasDocument()) {
    return {};
  }

  const std::vector<SelectionRemapTarget> selectionTargets = CaptureSelectionRemapTargets(app);

  svg::SVGDocument& document = app.document().document();
  if (!document.hasSourceStore() || document.source() != previousSource) {
    return {};
  }

  xml::ApplySourceEditResult result = app.document().applySourceEdit(xml::XMLEditIntent{
      .range = SourceRange{FileOffset::Offset(edit.offset),
                           FileOffset::Offset(edit.offset + edit.removedLength)},
      .replacement = edit.replacement,
      .sourceVersion = document.sourceVersion(),
  });

  if (!result.applied) {
    return StructuredApplyResult{.refusedAtLimit = result.limitExceeded};
  }

  if (!result.diagnostic.has_value()) {
    RemapSelectionAfterStructuredSourceEdit(app, selectionTargets);
  }

  return SourceEditRecoveryResult(document, result.scope);
}

/// Append a structural fingerprint of \p element to \p out: a pre-order
/// `tag#id(children)` string. It is intentionally robust to formatting,
/// whitespace, and attribute *values* but sensitive to element
/// insert/delete/reorder/rename - exactly the desync an ambiguous whole-text
/// diff can introduce when it misclassifies a structural change as an attribute
/// edit.
void AppendStructuralFingerprint(const svg::SVGElement& element, std::string* out) {
  out->append(std::string(std::string_view(element.tagName().name)));
  out->push_back('#');
  if (std::optional<RcString> id = element.getAttribute(xml::XMLQualifiedNameRef("id"));
      id.has_value()) {
    out->append(id->str());
  }
  out->push_back('(');
  for (std::optional<svg::SVGElement> child = element.firstChild(); child.has_value();
       child = child->nextSibling()) {
    AppendStructuralFingerprint(*child, out);
  }
  out->push_back(')');
}

std::string StructuralFingerprint(const svg::SVGElement& root) {
  std::string fingerprint;
  AppendStructuralFingerprint(root, &fingerprint);
  return fingerprint;
}

/// Validate ambiguous whole-text changes only under the admitted editor parser policy.
/// Well-formed bytes may still leave stale tree shape or an unreconciled source span.
void ReconcileWholeTextSource(EditorApp& app, std::string_view newSource) {
  if (!app.document().usesEditorParserForSourceRecovery()) {
    return;
  }
  if (!app.document().document().withReadAccess([&](svg::DocumentReadAccess&) {
        return CanRecoverWithEditorParser(
            xml::XMLParser::SourceOptions(app.document().document().xmlDocument()));
      })) {
    return;
  }
  ParseWarningSink warningSink;
  ParseResult<svg::SVGDocument> freshParse =
      svg::parser::SVGParser::ParseSVG(newSource, warningSink, EditorParseOptions());
  if (freshParse.hasResult()) {
    const bool treeStale = app.document().document().xmlDocument().sourceDiagnostic().has_value() ||
                           StructuralFingerprint(app.document().document().svgElement()) !=
                               StructuralFingerprint(freshParse.result().svgElement());
    if (treeStale) {
      // A remount here is reconciliation for an ordinary keystroke, not a document load, so it
      // keeps the undo timeline the same way the writeback reparse below does.
      (void)QueueEditorSourceRecovery(app, newSource, /*preserveUndo=*/true);
    }
  }
}

/// Apply a whole-text change as one edit. The caller handles a result that is not applied.
StructuredApplyResult TryApplyStructuredSourceChange(EditorApp& app,
                                                     std::string_view previousSource,
                                                     std::string_view newSource) {
  std::optional<SourceTextEdit> edit = BuildSingleSourceTextEdit(previousSource, newSource);
  if (!edit.has_value()) {
    return {};
  }

  const StructuredApplyResult result = TryApplyStructuredSourceEdit(app, previousSource, *edit);
  if (!result.applied || result.recoveryBlocked ||
      (result.needsDocumentReplace && !app.document().usesEditorParserForSourceRecovery())) {
    return result;
  }
  if (result.needsDocumentReplace || app.document().document().source() != newSource) {
    (void)QueueEditorSourceRecovery(app, newSource, result.preserveUndoOnRecovery);
    return result;
  }

  ReconcileWholeTextSource(app, newSource);
  return result;
}

}  // namespace

void QueueSourceWritebackReparse(EditorApp& app, std::string_view newSource,
                                 std::string* previousSourceText,
                                 std::optional<std::string>* lastWritebackSourceText) {
  *previousSourceText = std::string(newSource);
  *lastWritebackSourceText = *previousSourceText;

  app.applyMutation(
      EditorCommand::ReplaceDocumentCommand(*previousSourceText, /*preserveUndoOnReparse=*/true));
}

DispatchSourceTextChangeResult DispatchSourceTextChange(
    EditorApp& app, std::string_view newSource, std::string* previousSourceText,
    std::optional<std::string>* lastWritebackSourceText) {
  if (lastWritebackSourceText->has_value() && newSource == **lastWritebackSourceText) {
    *previousSourceText = std::string(newSource);
    lastWritebackSourceText->reset();
    return DispatchSourceTextChangeResult{
        .dispatchedMutation = false,
        .skippedSelfWriteback = true,
    };
  }

  if (newSource == *previousSourceText) {
    return {};
  }

  lastWritebackSourceText->reset();
  const StructuredApplyResult result =
      TryApplyStructuredSourceChange(app, *previousSourceText, newSource);
  if (result.refusedAtLimit) {
    return DispatchSourceTextChangeResult{.refusedAtLimit = true};
  }

  if (!result.applied) {
    (void)QueueEditorSourceRecovery(app, newSource);
  }

  *previousSourceText = std::string(newSource);
  return DispatchSourceTextChangeResult{
      .dispatchedMutation = true,
      .skippedSelfWriteback = false,
  };
}

/// Apply all of a batch as one edit after a limit refused one of its edits. The result of the batch
/// can fit although a step of it does not.
///
/// @param app Active editor document owner.
/// @param newSource Source text after the batch.
/// @param workingSource Source of the document. Set to \p newSource unless the edit is refused.
/// @return False if a limit refuses this edit too.
bool ApplyRefusedBatchAsOneEdit(EditorApp& app, std::string_view newSource,
                                std::string* workingSource) {
  const std::optional<SourceTextEdit> edit = BuildSingleSourceTextEdit(*workingSource, newSource);
  if (!edit.has_value()) {
    app.document().discardRefusedEditDiagnostic();
    return true;
  }
  const StructuredApplyResult result = TryApplyStructuredSourceEdit(app, *workingSource, *edit);
  if (result.refusedAtLimit) {
    return false;
  }
  if (!result.recoveryBlocked && (!result.applied || result.needsDocumentReplace)) {
    (void)QueueEditorSourceRecovery(app, newSource, result.preserveUndoOnRecovery);
  }
  *workingSource = std::string(newSource);
  return true;
}

/// Each source batch requests at most one full recovery; a blocked policy keeps its raw edits.
///
/// @return False if a limit refused the batch. \p workingSource is then the source of the document.
bool ApplySourceIntentBatch(EditorApp& app, const std::vector<SourceEditIntent>& intents,
                            std::string_view newSource, std::string* workingSource) {
  for (const SourceEditIntent& intent : intents) {
    std::optional<std::string> nextSource = ApplySourceTextEdit(*workingSource, intent);
    if (!nextSource.has_value()) {
      (void)QueueEditorSourceRecovery(app, newSource);
      *workingSource = std::string(newSource);
      return true;
    }

    const SourceTextEdit edit{
        .offset = intent.offset,
        .removedLength = intent.removedLength,
        .replacement = intent.replacement,
    };
    const StructuredApplyResult result = TryApplyStructuredSourceEdit(app, *workingSource, edit);
    if (result.refusedAtLimit) {
      return intents.size() > 1 && ApplyRefusedBatchAsOneEdit(app, newSource, workingSource);
    }
    if (result.recoveryBlocked ||
        (result.needsDocumentReplace && !app.document().usesEditorParserForSourceRecovery())) {
      *workingSource = std::move(*nextSource);
      continue;
    }
    if (!result.applied || result.needsDocumentReplace) {
      (void)QueueEditorSourceRecovery(app, newSource, result.preserveUndoOnRecovery);
      *workingSource = std::string(newSource);
      return true;
    }

    if (app.document().document().source() != *nextSource) {
      (void)QueueEditorSourceRecovery(app, newSource);
      *workingSource = std::string(newSource);
      return true;
    }

    *workingSource = std::move(*nextSource);
  }
  return true;
}

DispatchSourceTextChangeResult DispatchSourceEditIntents(
    EditorApp& app, const std::vector<SourceEditIntent>& intents, std::string_view newSource,
    std::string* previousSourceText, std::optional<std::string>* lastWritebackSourceText) {
  if (lastWritebackSourceText->has_value() && newSource == **lastWritebackSourceText) {
    *previousSourceText = std::string(newSource);
    lastWritebackSourceText->reset();
    return DispatchSourceTextChangeResult{
        .dispatchedMutation = false,
        .skippedSelfWriteback = true,
    };
  }

  if (newSource == *previousSourceText) {
    return {};
  }

  if (intents.empty()) {
    return DispatchSourceTextChange(app, newSource, previousSourceText, lastWritebackSourceText);
  }

  std::string workingSource = *previousSourceText;
  lastWritebackSourceText->reset();
  if (!ApplySourceIntentBatch(app, intents, newSource, &workingSource)) {
    const bool appliedEarlierIntents = workingSource != *previousSourceText;
    *previousSourceText = std::move(workingSource);
    return DispatchSourceTextChangeResult{
        .dispatchedMutation = appliedEarlierIntents,
        .refusedAtLimit = true,
    };
  }

  if (workingSource != newSource) {
    (void)QueueEditorSourceRecovery(app, newSource);
  }

  *previousSourceText = std::string(newSource);
  return DispatchSourceTextChangeResult{
      .dispatchedMutation = true,
      .skippedSelfWriteback = false,
  };
}

namespace {

bool CanCommitDocumentSourceEdit(EditorApp& app, const SourceEditIntent& edit) {
  if (!app.structuredEditingEnabled() || !app.hasDocument() ||
      app.document().hasPendingMutations() || app.document().lastParseError()) {
    return false;
  }
  if (!app.document().usesEditorParserForSourceRecovery()) {
    return false;
  }
  auto& document = app.document().document();
  return document.withReadAccess([&](svg::DocumentReadAccess&) {
    const auto size = document.source().size();
    return edit.offset <= size && edit.removedLength <= size - edit.offset &&
           CanRecoverWithEditorParser(xml::XMLParser::SourceOptions(document.xmlDocument()));
  });
}

bool ProjectCommittedSource(EditorApp& app, const xml::ApplySourceEditResult& result,
                            const std::vector<SelectionRemapTarget>& beforeSelection) {
  if (result.scope == xml::ReparseScope::Document) {
    const auto source = std::string(app.document().document().source());
    if (!QueueEditorSourceRecovery(app, source)) {
      return false;
    }
    std::ignore = app.flushFrame();
    return !app.document().hasPendingMutations() && !app.document().lastParseError();
  }
  if (result.diagnostic) {
    return false;
  }
  RemapSelectionAfterStructuredSourceEdit(app, beforeSelection);
  return true;
}

bool ValidateStructuredSourceEdits(EditorApp& app, std::span<const SourceEditIntent> edits) {
  if (edits.empty()) {
    return false;
  }
  for (std::size_t i = 0; i < edits.size(); ++i) {
    if (!CanCommitDocumentSourceEdit(app, edits[i])) {
      return false;
    }
    if (i > 0 && edits[i].offset < edits[i - 1].offset + edits[i - 1].removedLength) {
      return false;
    }
  }
  return true;
}

void RollbackCommittedSource(EditorApp& app, std::string_view before) {
  if (QueueEditorSourceRecovery(app, before)) {
    std::ignore = app.flushFrame();
  }
}

struct CommittedSourceStepResult {
  bool ok = false;
  bool needsRollback = false;
  xml::XMLSourceDelta delta;
};

CommittedSourceStepResult ApplyCommittedSourceEditStep(
    EditorApp& app, const SourceEditIntent& edit, std::ptrdiff_t offsetShift,
    std::uint64_t expectedVersion, bool multiEdit, bool hasAppliedDeltas,
    const std::vector<SelectionRemapTarget>& selection) {
  const std::size_t shiftedOffset =
      static_cast<std::size_t>(static_cast<std::ptrdiff_t>(edit.offset) + offsetShift);
  auto result = app.document().applySourceEdit(xml::XMLEditIntent{
      .range = {FileOffset::Offset(shiftedOffset),
                FileOffset::Offset(shiftedOffset + edit.removedLength)},
      .replacement = edit.replacement,
      .sourceVersion = expectedVersion,
  });
  if (!result.applied || result.sourceDeltas.size() != 1) {
    return CommittedSourceStepResult{
        .ok = false,
        .needsRollback = hasAppliedDeltas || result.applied,
    };
  }
  if (multiEdit && result.scope == xml::ReparseScope::Document) {
    return CommittedSourceStepResult{.ok = false, .needsRollback = true};
  }
  if (!ProjectCommittedSource(app, result, selection)) {
    return CommittedSourceStepResult{.ok = false, .needsRollback = true};
  }
  return CommittedSourceStepResult{
      .ok = true,
      .needsRollback = false,
      .delta = result.sourceDeltas.front(),
  };
}

}  // namespace

std::optional<std::vector<xml::XMLSourceDelta>> CommitStructuredSourceEdits(
    EditorApp& app, std::span<const SourceEditIntent> edits, std::uint64_t sourceVersion) {
  if (!ValidateStructuredSourceEdits(app, edits)) {
    return std::nullopt;
  }

  const std::string before(app.document().document().source());
  const auto selection = CaptureSelectionRemapTargets(app);
  std::vector<xml::XMLSourceDelta> deltas;
  deltas.reserve(edits.size());

  std::ptrdiff_t offsetShift = 0;
  std::uint64_t expectedVersion = sourceVersion;
  const bool multiEdit = edits.size() > 1;
  for (const SourceEditIntent& edit : edits) {
    const CommittedSourceStepResult step = ApplyCommittedSourceEditStep(
        app, edit, offsetShift, expectedVersion, multiEdit, !deltas.empty(), selection);
    if (!step.ok) {
      if (step.needsRollback) {
        RollbackCommittedSource(app, before);
      }
      return std::nullopt;
    }
    offsetShift += static_cast<std::ptrdiff_t>(step.delta.insertedLength) -
                   static_cast<std::ptrdiff_t>(step.delta.removedLength);
    expectedVersion = app.document().document().sourceVersion();
    deltas.push_back(step.delta);
  }
  return deltas;
}

std::optional<xml::XMLSourceDelta> CommitStructuredSourceEdit(EditorApp& app,
                                                              const SourceEditIntent& edit,
                                                              std::uint64_t sourceVersion) {
  const SourceEditIntent single[1] = {edit};
  std::optional<std::vector<xml::XMLSourceDelta>> deltas =
      CommitStructuredSourceEdits(app, single, sourceVersion);
  if (!deltas.has_value() || deltas->size() != 1) {
    return std::nullopt;
  }
  return std::move(deltas->front());
}

}  // namespace donner::editor
