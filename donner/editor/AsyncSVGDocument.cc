#include "donner/editor/AsyncSVGDocument.h"

#include <algorithm>
#include <cmath>
#include <cstddef>

#include "donner/base/ParseWarningSink.h"
#include "donner/base/xml/XMLNode.h"
#include "donner/base/xml/XMLQualifiedName.h"
#include "donner/editor/EditorParseOptions.h"
#include "donner/editor/LockState.h"
#include "donner/editor/ShapeClipboardCommands.h"
#include "donner/svg/SVGGraphicsElement.h"
#include "donner/svg/SVGStyleElement.h"
#include "donner/svg/SVGTextContentElement.h"
#include "donner/svg/compositor/CompositorController.h"
#include "donner/svg/internal/AnimationSchedule.h"
#include "donner/svg/internal/TransientTransform.h"
#include "donner/svg/parser/SVGParser.h"

namespace donner::editor {

namespace {

constexpr std::size_t kMaxPublishedParseDiagnostics = 256;

std::vector<ParseDiagnostic> CopyWarnings(const ParseWarningSink& sink) {
  const auto& warnings = sink.warnings();
  const std::size_t count = std::min(warnings.size(), kMaxPublishedParseDiagnostics);
  return std::vector<ParseDiagnostic>(warnings.begin(), warnings.begin() + count);
}

bool ExceedsReplacementBatchNodeLimit(svg::SVGDocument& document, const EditorCommand& command) {
  const std::uint64_t remaining = document.xmlDocument().remainingSourceEditTreeNodeBudget();
  std::uint64_t needed = 0;
  for (const EditorCommand::ElementReplacement& replacement : command.replacements) {
    std::vector<svg::SVGElement> pending{replacement.replacement};
    while (!pending.empty()) {
      svg::SVGElement element = pending.back();
      pending.pop_back();
      if (!xml::XMLNode::TryCast(element.entityHandle()).has_value()) {
        if (needed == remaining) {
          return true;
        }
        ++needed;
      }
      for (std::optional<svg::SVGElement> child = element.firstChild(); child.has_value();
           child = child->nextSibling()) {
        pending.push_back(*child);
      }
    }
  }
  return false;
}

// Removing each original must not be refused once its replacement is staged, so check every
// condition removal depends on before staging anything.
bool OriginalsAreRemovable(const EditorCommand& command) {
  std::vector<Entity> originals;
  originals.reserve(command.replacements.size());
  for (const EditorCommand::ElementReplacement& replacement : command.replacements) {
    const std::optional<xml::XMLNode> node =
        xml::XMLNode::TryCast(replacement.original.entityHandle());
    if (!node.has_value() || !node->getNodeLocation().has_value() ||
        replacement.original.parentElement() != std::optional(replacement.parent)) {
      return false;
    }
    const Entity entity = replacement.original.entityHandle().entity();
    if (std::find(originals.begin(), originals.end(), entity) != originals.end()) {
      return false;
    }
    originals.push_back(entity);
  }
  // A nested original's source range moves with its ancestor's removal.
  for (const EditorCommand::ElementReplacement& replacement : command.replacements) {
    for (std::optional<svg::SVGElement> ancestor = replacement.parent; ancestor.has_value();
         ancestor = ancestor->parentElement()) {
      if (std::find(originals.begin(), originals.end(), ancestor->entityHandle().entity()) !=
          originals.end()) {
        return false;
      }
    }
  }
  return true;
}

struct ReplacementBatchEdits {
  bool failed = false;
  bool sourceRestored = false;
  std::optional<ParseDiagnostic> failure;
  std::vector<xml::XMLSourceDelta> sourceDeltas;
};

/// Staged replacement subtrees with the single source insertion each one made, oldest first.
struct StagedReplacements {
  std::vector<svg::SVGElement> elements;
  std::vector<xml::XMLSourceDelta> insertions;
  /// False when an insertion's source edit cannot be reverted exactly.
  bool revertible = true;
};

void AppendReplacementDeltas(ReplacementBatchEdits& edits,
                             const xml::ApplySourceEditResult& result) {
  edits.sourceDeltas.insert(edits.sourceDeltas.end(), result.sourceDeltas.begin(),
                            result.sourceDeltas.end());
}

void StageReplacementSubtrees(svg::SVGDocument& document, const EditorCommand& command,
                              ReplacementBatchEdits& edits, StagedReplacements& staged) {
  for (const EditorCommand::ElementReplacement& replacement : command.replacements) {
    xml::ApplySourceEditResult inserted =
        document.insertElement(replacement.parent, replacement.replacement, replacement.original);
    AppendReplacementDeltas(edits, inserted);
    if (inserted.applied && inserted.sourceDeltas.size() == 1) {
      staged.elements.push_back(replacement.replacement);
      staged.insertions.push_back(inserted.sourceDeltas.front());
    } else if (!inserted.sourceDeltas.empty()) {
      staged.revertible = false;
    }
    if (!inserted.applied || inserted.diagnostic.has_value()) {
      edits.failure = std::move(inserted.diagnostic);
      edits.failed = true;
      return;
    }
  }
}

void RemoveReplacementOriginals(svg::SVGDocument& document, const EditorCommand& command,
                                ReplacementBatchEdits& edits) {
  for (const EditorCommand::ElementReplacement& replacement : command.replacements) {
    xml::ApplySourceEditResult removed = document.removeElement(replacement.original);
    AppendReplacementDeltas(edits, removed);
    if (!removed.applied || removed.diagnostic.has_value()) {
      edits.failure = std::move(removed.diagnostic);
      edits.failed = true;
      return;
    }
  }
}

// Reverting the exact insertion deltas also removes the indentation each insertion added, so a
// refusal leaves byte-identical source and needs no document replacement.
void RollbackStagedReplacements(svg::SVGDocument& document, const StagedReplacements& staged,
                                ReplacementBatchEdits& edits) {
  if (staged.elements.empty() || !staged.revertible) {
    return;
  }
  const xml::ApplySourceEditResult reverted =
      document.revertElementInsertions(staged.elements, staged.insertions);
  AppendReplacementDeltas(edits, reverted);
}

ReplacementBatchEdits ApplyReplacementBatchEdits(svg::SVGDocument& document,
                                                 const EditorCommand& command,
                                                 std::string_view sourceBefore) {
  ReplacementBatchEdits edits;
  StagedReplacements staged;
  staged.elements.reserve(command.replacements.size());
  staged.insertions.reserve(command.replacements.size());
  // Nested DOM setters reuse this scope; no reader can observe a partial batch.
  [[maybe_unused]] svg::DocumentWriteAccess access = document.writeAccess();
  if (document.source() != sourceBefore) {
    edits.failed = true;
    edits.sourceRestored = true;
    return edits;
  }
  if (!OriginalsAreRemovable(command)) {
    edits.failure = ParseDiagnostic::Warning(
        "Text-to-outline selection no longer matches the document", FileOffset::Offset(0));
    edits.failed = true;
  } else if (ExceedsReplacementBatchNodeLimit(document, command)) {
    edits.failure = ParseDiagnostic::Warning(
        "Text-to-outline selection exceeds the tree-node limit", FileOffset::Offset(0));
    edits.failed = true;
  }
  if (!edits.failed) {
    StageReplacementSubtrees(document, command, edits, staged);
  }
  if (!edits.failed) {
    RemoveReplacementOriginals(document, command, edits);
  }
  if (edits.failed) {
    RollbackStagedReplacements(document, staged, edits);
    edits.sourceRestored = document.source() == sourceBefore &&
                           std::all_of(command.replacements.begin(), command.replacements.end(),
                                       [](const EditorCommand::ElementReplacement& replacement) {
                                         return replacement.original.parentElement().has_value();
                                       });
  }
  return edits;
}

bool DeferredCommandIsLocked(const EditorCommand& command) {
  if (!command.deferLayerLockCheck) {
    return false;
  }
  if (command.kind == EditorCommand::Kind::ReplaceElements) {
    return std::any_of(command.replacements.begin(), command.replacements.end(),
                       [](const EditorCommand::ElementReplacement& replacement) {
                         return IsLocked(replacement.original);
                       });
  }
  return command.element.has_value() && IsLocked(*command.element);
}

bool InvalidatesExistingCompositedPixels(const EditorCommand& command) {
  switch (command.kind) {
    case EditorCommand::Kind::SetAttribute:
    case EditorCommand::Kind::RemoveAttribute:
    case EditorCommand::Kind::SetTextContent: return command.element.has_value();

    case EditorCommand::Kind::SetTransform:
    case EditorCommand::Kind::ReplaceDocument:
    case EditorCommand::Kind::InsertElement:
    case EditorCommand::Kind::ReplaceElements:
    case EditorCommand::Kind::DeleteElement:
    case EditorCommand::Kind::PasteShapes:
    case EditorCommand::Kind::InsertText: return false;
  }
  return false;
}

}  // namespace

AsyncSVGDocument::AsyncSVGDocument() = default;

void AsyncSVGDocument::publishParseDiagnostics(std::vector<ParseDiagnostic> warnings,
                                               std::optional<ParseDiagnostic> fatalError) {
  lastParseError_ = fatalError;
  if (warnings.size() > kMaxPublishedParseDiagnostics) {
    warnings.resize(kMaxPublishedParseDiagnostics);
  }
  if (fatalError.has_value() && warnings.size() == kMaxPublishedParseDiagnostics) {
    warnings.pop_back();
  }
  parseDiagnostics_ = std::move(warnings);
  if (fatalError.has_value()) {
    parseDiagnostics_.push_back(std::move(*fatalError));
  }
  ++parseDiagnosticsRevision_;
}

void AsyncSVGDocument::captureSourceRecoveryPolicy() {
  document_->withReadAccess([&](svg::DocumentReadAccess&) {
    const auto store = document_->xmlDocument().sharedSourceStore();
    const auto resources = document_->resourcePolicySnapshot();
    if (!store || !resources) {
      sourceRecoveryPolicy_.reset();
      return;
    }
    sourceRecoveryPolicy_ = SourceRecoveryPolicy{
        .parserOptions = *xml::XMLParser::SourceOptions(document_->xmlDocument()),
        .sourceLimits = store->resourceLimits(),
        .sourceStore = store,
        .resources = *resources,
    };
  });
}

bool AsyncSVGDocument::SourceRecoveryPolicy::matchesSource(const xml::XMLDocument& document) const {
  const auto* store = document.sourceStore();
  if (!store || sourceStore.lock().get() != store) {
    return false;
  }
  const auto& limits = store->resourceLimits();
  return xml::XMLParser::SourceOptions(document) == parserOptions &&
         limits.maximumSourceSize == sourceLimits.maximumSourceSize &&
         limits.maximumLiveAnchorCount == sourceLimits.maximumLiveAnchorCount &&
         limits.maximumAnchorUpdateWorkPerEdit == sourceLimits.maximumAnchorUpdateWorkPerEdit;
}

bool AsyncSVGDocument::usesEditorParserForSourceRecovery() const {
  return sourceRecoveryState().has_value();
}

std::optional<EditorCommand::SourceRecoveryState> AsyncSVGDocument::sourceRecoveryState() const {
  if (!document_ || !sourceRecoveryPolicy_) {
    return std::nullopt;
  }
  return document_->withReadAccess(
      [&](svg::DocumentReadAccess&) -> std::optional<EditorCommand::SourceRecoveryState> {
        if (!sourceRecoveryPolicy_->matchesSource(document_->xmlDocument()) ||
            document_->resourcePolicySnapshot() != sourceRecoveryPolicy_->resources) {
          return std::nullopt;
        }
        return EditorCommand::SourceRecoveryState{documentGeneration(), document_->sourceVersion()};
      });
}

void AsyncSVGDocument::setDocument(svg::SVGDocument document) {
  document_ = std::move(document);
  sourceRecoveryPolicy_.reset();
  queue_.clear();
  unmirroredSourceDeltas_.clear();
  unmirroredSourceDeltasOverflowed_ = false;
  publishParseDiagnostics({}, std::nullopt);
  pendingStructuralRemap_.clear();
  frameVersion_.fetch_add(1, std::memory_order_release);
  documentGeneration_.fetch_add(1, std::memory_order_release);
  ++nonTransformRevision_;
}

AsyncSVGDocument::ReplaceKind AsyncSVGDocument::setDocumentMaybeStructural(
    svg::SVGDocument newDocument) {
  sourceRecoveryPolicy_.reset();
  // If there's no current document, a structural remap isn't meaningful -
  // just install the new one like a regular `setDocument`.
  if (!document_.has_value()) {
    setDocument(std::move(newDocument));
    return ReplaceKind::FullReplace;
  }
  const std::optional<Vector2i> preservedCanvasSize = document_->canvasSizeOverride();

  // Build the remap BEFORE the swap. The walker needs both documents'
  // XML trees live; once we move `newDocument` into `document_`, the
  // old document is gone. Note this runs on the UI thread with no
  // locking - consistent with the existing `setDocument` contract that
  // only the UI thread touches the document outside a render.
  auto remap = svg::compositor::BuildStructuralEntityRemap(*document_, newDocument);
  const bool structural = !remap.empty();
  if (structural && preservedCanvasSize.has_value()) {
    // Preserve only an explicit canvas constraint, including its original aspect-fit bounds.
    // Copying the derived canvasSize() would freeze automatic SVG sizing across source edits.
    newDocument.setCanvasSize(preservedCanvasSize->x, preservedCanvasSize->y);
  }

  // Swap the document. We can't call `setDocument` directly because it
  // clears `pendingStructuralRemap_` - we want to populate it right
  // after.
  document_ = std::move(newDocument);
  queue_.clear();
  unmirroredSourceDeltas_.clear();
  unmirroredSourceDeltasOverflowed_ = false;
  publishParseDiagnostics({}, std::nullopt);
  frameVersion_.fetch_add(1, std::memory_order_release);
  documentGeneration_.fetch_add(1, std::memory_order_release);
  ++nonTransformRevision_;

  if (structural) {
    pendingStructuralRemap_ = std::move(remap);
    return ReplaceKind::Structural;
  }
  pendingStructuralRemap_.clear();
  return ReplaceKind::FullReplace;
}

void AsyncSVGDocument::appendUnmirroredSourceDeltas(
    const std::vector<xml::XMLSourceDelta>& sourceDeltas) {
  if (unmirroredSourceDeltasOverflowed_) {
    return;
  }

  if (unmirroredSourceDeltas_.size() + sourceDeltas.size() > kMaxUnmirroredSourceDeltas) {
    unmirroredSourceDeltas_.clear();
    unmirroredSourceDeltas_.shrink_to_fit();
    unmirroredSourceDeltasOverflowed_ = true;
    return;
  }

  unmirroredSourceDeltas_.insert(unmirroredSourceDeltas_.end(), sourceDeltas.begin(),
                                 sourceDeltas.end());
}

bool AsyncSVGDocument::flushFrame() {
  lastFlushResult_ = {};
  if (queue_.empty()) {
    return false;
  }

  queue_.discardStaleSourceRecoveries(sourceRecoveryState());
  auto queueFlush = queue_.flush();
  if (queueFlush.effectiveCommands.empty()) {
    return false;
  }

  lastFlushResult_ = FlushResult{
      .appliedCommands = false,
      .onlyTransformCommands = true,
      .replacedDocument = queueFlush.hadReplaceDocument,
      .preserveUndoOnReparse = queueFlush.preserveUndoOnReparse,
  };
  std::unordered_map<Entity, Entity> activeStructuralRemap;
  const std::span<EditorCommand> commands(queueFlush.effectiveCommands);
  for (std::size_t i = 0; i < commands.size(); ++i) {
    if (const std::size_t batchCount = countContiguousDeleteBatch(commands.subspan(i));
        batchCount >= 2) {
      applyDeleteBatch(commands.subspan(i, batchCount), activeStructuralRemap);
      i += batchCount - 1;
      continue;
    }
    if (applyQueuedCommand(commands[i], activeStructuralRemap)) {
      break;
    }
  }

  if (!lastFlushResult_.appliedCommands) {
    std::string pasteError = std::move(lastFlushResult_.pasteError);
    lastFlushResult_ = {};
    lastFlushResult_.pasteError = std::move(pasteError);
    return false;
  }
  if (!lastFlushResult_.onlyTransformCommands) {
    ++nonTransformRevision_;
  }
  appendUnmirroredSourceDeltas(lastFlushResult_.sourceDeltas);
  frameVersion_.fetch_add(1, std::memory_order_release);
  return true;
}

bool AsyncSVGDocument::applyQueuedCommand(
    EditorCommand& command, std::unordered_map<Entity, Entity>& activeStructuralRemap) {
  if (!activeStructuralRemap.empty()) {
    remapCommandTargets(&command, activeStructuralRemap);
  }
  if (DeferredCommandIsLocked(command)) {
    return false;
  }
  // A replacement batch or paste can be refused without changing the document.
  if (command.kind != EditorCommand::Kind::ReplaceElements &&
      command.kind != EditorCommand::Kind::PasteShapes) {
    recordAppliedCommand(command);
  }
  applyOne(command);
  if (lastFlushResult_.rolledBackReplacementBatch) {
    // The rollback replaced the document. Later handles belong to the old entity space.
    return true;
  }
  if (command.kind == EditorCommand::Kind::ReplaceDocument) {
    activeStructuralRemap = pendingStructuralRemap_;
  }
  return false;
}

std::size_t AsyncSVGDocument::countContiguousDeleteBatch(
    std::span<const EditorCommand> remaining) const {
  if (!document_.has_value() || !document_->hasSourceStore()) {
    return 0;
  }
  std::size_t count = 0;
  while (count < remaining.size() && remaining[count].kind == EditorCommand::Kind::DeleteElement) {
    ++count;
  }
  return count;
}

void AsyncSVGDocument::applyDeleteBatch(
    std::span<EditorCommand> run, const std::unordered_map<Entity, Entity>& activeStructuralRemap) {
  std::vector<svg::SVGElement> elements;
  elements.reserve(run.size());
  for (EditorCommand& command : run) {
    if (!activeStructuralRemap.empty()) {
      remapCommandTargets(&command, activeStructuralRemap);
    }
    if (DeferredCommandIsLocked(command)) {
      continue;
    }
    recordAppliedCommand(command);
    if (command.element.has_value()) {
      elements.push_back(*command.element);
    }
  }

  if (elements.empty()) {
    return;
  }

  xml::ApplySourceEditResult result = elements.size() == 1
                                          ? document_->removeElement(elements.front())
                                          : document_->removeElements(elements);
  lastFlushResult_.sourceDeltas.insert(lastFlushResult_.sourceDeltas.end(),
                                       result.sourceDeltas.begin(), result.sourceDeltas.end());
}

void AsyncSVGDocument::recordAppliedCommand(const EditorCommand& cmd) {
  lastFlushResult_.appliedCommands = true;
  lastFlushResult_.onlyTransformCommands &= cmd.kind == EditorCommand::Kind::SetTransform;
  if (cmd.kind == EditorCommand::Kind::DeleteElement) {
    lastFlushResult_.removedElements = true;
  }
  if (InvalidatesExistingCompositedPixels(cmd)) {
    lastFlushResult_.cacheInvalidatedElements.push_back(cmd.element->entity());
  }
}

bool AsyncSVGDocument::dispatchMouseEvent(svg::EventType type, const svg::SVGElement& target,
                                          std::span<const svg::SVGElement> instancePath) {
  if (!document_) {
    return false;
  }
  const auto access = document_->tryWriteAccess();
  if (!access.has_value() || !document_->dispatchMouseEvent(type, target, instancePath)) {
    return false;
  }
  frameVersion_.fetch_add(1, std::memory_order_release);
  ++nonTransformRevision_;
  return true;
}

bool AsyncSVGDocument::restartAnimations() {
  if (!document_) {
    return false;
  }
  const auto access = document_->tryWriteAccess();
  if (!access.has_value()) {
    return false;
  }
  document_->restartAnimations();
  frameVersion_.fetch_add(1, std::memory_order_release);
  ++nonTransformRevision_;
  return true;
}

std::optional<AsyncSVGDocument::PreviewRange> AsyncSVGDocument::previewRange() {
  if (!document_) {
    return std::nullopt;
  }
  const auto access = document_->tryWriteAccess();
  if (!access) {
    return std::nullopt;
  }
  auto [duration, loops] = svg::internal::PreviewRange(access->registry());
  return PreviewRange{duration, loops};
}

AsyncSVGDocument::AnimationFrameSchedule AsyncSVGDocument::nextAnimationFrameSchedule() {
  if (!document_) {
    return {};
  }
  const auto access = document_->tryWriteAccess();
  if (!access.has_value()) {
    return {};
  }
  Registry& registry = access->registry();
  return AnimationFrameSchedule{
      .available = true,
      .currentTime = document_->currentTime(),
      .nextFrameTime = svg::internal::NextAnimationFrameTime(registry),
  };
}

bool AsyncSVGDocument::setAnimationTime(double seconds) {
  if (!document_ || !std::isfinite(seconds)) {
    return false;
  }
  const auto access = document_->tryWriteAccess();
  if (!access.has_value() || document_->currentTime() == seconds) {
    return false;
  }
  document_->setTime(seconds);
  frameVersion_.fetch_add(1, std::memory_order_release);
  ++nonTransformRevision_;
  return true;
}

bool AsyncSVGDocument::refreshFontResources() {
  if (!document_ || !document_->refreshFontResources()) {
    return false;
  }
  ++fontResourceRevision_;
  frameVersion_.fetch_add(1, std::memory_order_release);
  ++nonTransformRevision_;
  return true;
}

void AsyncSVGDocument::remapCommandTargets(EditorCommand* command,
                                           const std::unordered_map<Entity, Entity>& remap) {
  if (!document_.has_value() || command == nullptr) {
    return;
  }

  Registry& registry = document_->unsafeRegistry();
  auto remapElement = [&](std::optional<svg::SVGElement>* element) {
    if (element == nullptr || !element->has_value()) {
      return;
    }

    const Entity oldEntity = (*element)->entity();
    auto it = remap.find(oldEntity);
    if (it == remap.end() || it->second == entt::null || !registry.valid(it->second)) {
      return;
    }

    *element = svg::SVGElement(EntityHandle(registry, it->second));
  };

  remapElement(&command->element);
  remapElement(&command->parentElement);
  remapElement(&command->referenceElement);
  for (EditorCommand::ElementReplacement& replacement : command->replacements) {
    std::optional<svg::SVGElement> parent = replacement.parent;
    std::optional<svg::SVGElement> original = replacement.original;
    std::optional<svg::SVGElement> next = replacement.replacement;
    remapElement(&parent);
    remapElement(&original);
    remapElement(&next);
    replacement = EditorCommand::ElementReplacement{*parent, *original, *next};
  }
}

xml::ApplySourceEditResult AsyncSVGDocument::applySourceEdit(const xml::XMLEditIntent& intent) {
  if (!document_.has_value()) {
    xml::ApplySourceEditResult result;
    result.diagnostic =
        ParseDiagnostic::Error("Cannot apply source edit without a loaded document", intent.range);
    publishParseDiagnostics({}, result.diagnostic);
    return result;
  }

  xml::ApplySourceEditResult result = document_->applySourceEdit(intent);
  publishParseDiagnostics({}, result.diagnostic);

  if (result.applied || !result.mutations.empty()) {
    frameVersion_.fetch_add(1, std::memory_order_release);
    ++nonTransformRevision_;
  }

  return result;
}

void AsyncSVGDocument::discardRefusedEditDiagnostic() {
  if (document_.has_value()) {
    publishParseDiagnostics({}, document_->withReadAccess([this](svg::DocumentReadAccess&) {
      return document_->xmlDocument().sourceDiagnostic();
    }));
  }
}

bool AsyncSVGDocument::loadFromString(std::string_view svgBytes) {
  ParseWarningSink sink;
  auto result = svg::parser::SVGParser::ParseSVG(svgBytes, sink, EditorParseOptions());
  if (result.hasError()) {
    // Stash the diagnostic so the source pane can show a line marker.
    // Leave the existing document in place - the user can keep editing
    // until the source parses again. We deliberately do NOT bump the
    // frame version: the renderer's view of the document is unchanged,
    // and the source pane polls `lastParseError()` directly.
    publishParseDiagnostics(CopyWarnings(sink), std::move(result.error()));
    return false;
  }
  setDocument(std::move(result.result()));
  captureSourceRecoveryPolicy();
  publishParseDiagnostics(CopyWarnings(sink), std::nullopt);
  return true;
}

void AsyncSVGDocument::applyReplacementBatch(const EditorCommand& command) {
  if (command.replacements.empty()) {
    return;
  }

  const std::string sourceBefore = document_->withReadAccess(
      [this](svg::DocumentReadAccess&) { return std::string(document_->source()); });
  const bool priorApplied = lastFlushResult_.appliedCommands;
  ReplacementBatchEdits edits = ApplyReplacementBatchEdits(*document_, command, sourceBefore);
  if (!edits.failed) {
    lastFlushResult_.sourceDeltas.insert(lastFlushResult_.sourceDeltas.end(),
                                         edits.sourceDeltas.begin(), edits.sourceDeltas.end());
    recordAppliedCommand(command);
    lastFlushResult_.removedElements = true;
    return;
  }

  if (!edits.sourceRestored) {
    // Fail-safe for a broken edit invariant: removal of a checked original or the exact revert of
    // its own insertions was refused. Earlier edits in this flush are incorporated in sourceBefore.
    ParseWarningSink rollbackSink;
    auto rollbackParsed =
        svg::parser::SVGParser::ParseSVG(sourceBefore, rollbackSink, EditorParseOptions());
    if (rollbackParsed.hasError()) {
      publishParseDiagnostics(CopyWarnings(rollbackSink), std::move(rollbackParsed.error()));
      return;
    }
    (void)setDocumentMaybeStructural(std::move(rollbackParsed).result());
    captureSourceRecoveryPolicy();
    lastFlushResult_.sourceDeltas.clear();
    recordAppliedCommand(command);
    lastFlushResult_.replacedDocument = true;
    lastFlushResult_.preserveUndoOnReparse = true;
    lastFlushResult_.rolledBackReplacementBatch = true;
    lastFlushResult_.hadPriorAppliedCommandsOnRollback = priorApplied;
  }
  const ParseDiagnostic refusal = edits.failure.value_or(
      ParseDiagnostic::Error("Text-to-outline batch was refused", FileOffset::Offset(0)));
  publishParseDiagnostics({ParseDiagnostic::Warning(refusal.reason, refusal.range)}, std::nullopt);
}

void AsyncSVGDocument::applyInsertText(const EditorCommand& command) {
  if (!command.parentElement.has_value() || !command.element.has_value()) {
    return;
  }
  // Insert before setting text: projection initially serializes an empty element.
  svg::SVGElement textElement = *command.element;
  xml::ApplySourceEditResult result =
      document_->insertElement(*command.parentElement, textElement, command.referenceElement);
  lastFlushResult_.sourceDeltas.insert(lastFlushResult_.sourceDeltas.end(),
                                       result.sourceDeltas.begin(), result.sourceDeltas.end());
  if (result.diagnostic.has_value()) {
    publishParseDiagnostics({}, std::move(result.diagnostic));
  }
  if (textElement.isa<svg::SVGTextContentElement>()) {
    if (!command.textContent.empty()) {
      xml::ApplySourceEditResult textResult =
          document_->setElementTextContent(textElement, command.textContent);
      lastFlushResult_.sourceDeltas.insert(lastFlushResult_.sourceDeltas.end(),
                                           textResult.sourceDeltas.begin(),
                                           textResult.sourceDeltas.end());
      if (textResult.diagnostic.has_value() && !lastParseError_.has_value()) {
        publishParseDiagnostics({}, std::move(textResult.diagnostic));
      }
    }
    textElement.cast<svg::SVGTextContentElement>().setTextContent(command.textContent);
  }
}

void AsyncSVGDocument::applyPasteShapes(const EditorCommand& command) {
  if (!document_.has_value()) {
    return;
  }
  const PastePlacement placement =
      command.pasteInFront ? PastePlacement::InFrontNoOffset : PastePlacement::EndOfRootOffset;
  PasteShapesResult pasteResult =
      pasteShapes(*document_, command.pastePayload, placement, command.parentElement);
  if (!pasteResult.ok) {
    lastFlushResult_.pasteError = std::move(pasteResult.error);
    return;
  }
  recordAppliedCommand(command);
  lastFlushResult_.sourceDeltas.insert(lastFlushResult_.sourceDeltas.end(),
                                       pasteResult.sourceDeltas.begin(),
                                       pasteResult.sourceDeltas.end());
  lastFlushResult_.pastedElements = std::move(pasteResult.pastedElements);
}

void AsyncSVGDocument::applyReplaceDocument(const EditorCommand& command) {
  ParseWarningSink sink;
  auto result = svg::parser::SVGParser::ParseSVG(command.bytes, sink, EditorParseOptions());
  if (result.hasError()) {
    publishParseDiagnostics(CopyWarnings(sink), std::move(result.error()));
    return;
  }
  (void)setDocumentMaybeStructural(std::move(result).result());
  captureSourceRecoveryPolicy();
  publishParseDiagnostics(CopyWarnings(sink), std::nullopt);
}

void AsyncSVGDocument::applyElementMutation(const EditorCommand& command) {
  if (!command.element.has_value()) {
    return;
  }
  svg::SVGElement element = *command.element;
  if (command.kind == EditorCommand::Kind::SetTransform) {
    // Per-frame drag previews update the transient layout transform without mutating document
    // source text; mouse-up writes back the final attribute using the pre-drag source offsets.
    svg::internal::SetTransientElementTransform(element, command.transform);
    return;
  }
  xml::ApplySourceEditResult result;
  if (command.kind == EditorCommand::Kind::SetAttribute) {
    result = document_->setElementAttribute(
        element,
        xml::XMLQualifiedNameRef(std::string_view(command.attributeNamespacePrefix),
                                 std::string_view(command.attributeName)),
        command.attributeValue);
  } else if (command.kind == EditorCommand::Kind::RemoveAttribute) {
    result =
        document_->removeElementAttribute(element, xml::XMLQualifiedNameRef(command.attributeName));
  } else if (command.kind == EditorCommand::Kind::InsertElement &&
             command.parentElement.has_value()) {
    result = document_->insertElement(*command.parentElement, element, command.referenceElement);
  } else if (command.kind == EditorCommand::Kind::DeleteElement) {
    result = document_->removeElement(element);
  }
  lastFlushResult_.sourceDeltas.insert(lastFlushResult_.sourceDeltas.end(),
                                       result.sourceDeltas.begin(), result.sourceDeltas.end());
  if (command.kind == EditorCommand::Kind::InsertElement && result.diagnostic.has_value()) {
    publishParseDiagnostics({}, std::move(result.diagnostic));
  }
}

void AsyncSVGDocument::applySetTextContent(const EditorCommand& command) {
  if (!command.element.has_value()) {
    return;
  }
  svg::SVGElement textElement = *command.element;
  if (!command.textSpanEdits.empty()) {
    xml::ApplySourceEditResult spanResult =
        document_->replaceElementTextSpans(textElement, command.textSpanEdits);
    if (spanResult.applied || !spanResult.sourceDeltas.empty()) {
      lastFlushResult_.sourceDeltas.insert(lastFlushResult_.sourceDeltas.end(),
                                           spanResult.sourceDeltas.begin(),
                                           spanResult.sourceDeltas.end());
      if (spanResult.diagnostic.has_value() && !lastParseError_.has_value()) {
        publishParseDiagnostics({}, std::move(spanResult.diagnostic));
      }
      return;
    }
  }
  xml::ApplySourceEditResult result =
      document_->setElementTextContent(textElement, command.textContent);
  lastFlushResult_.sourceDeltas.insert(lastFlushResult_.sourceDeltas.end(),
                                       result.sourceDeltas.begin(), result.sourceDeltas.end());
  if (result.diagnostic.has_value() && !lastParseError_.has_value()) {
    publishParseDiagnostics({}, std::move(result.diagnostic));
  }
  if (textElement.isa<svg::SVGTextContentElement>()) {
    textElement.cast<svg::SVGTextContentElement>().setTextContent(command.textContent);
  } else if (textElement.isa<svg::SVGStyleElement>()) {
    textElement.cast<svg::SVGStyleElement>().setTextContent(command.textContent);
  }
}

void AsyncSVGDocument::applyOne(const EditorCommand& command) {
  switch (command.kind) {
    case EditorCommand::Kind::SetTransform:
    case EditorCommand::Kind::SetAttribute:
    case EditorCommand::Kind::RemoveAttribute:
    case EditorCommand::Kind::InsertElement:
    case EditorCommand::Kind::DeleteElement: applyElementMutation(command); break;
    case EditorCommand::Kind::ReplaceDocument: applyReplaceDocument(command); break;
    case EditorCommand::Kind::ReplaceElements: applyReplacementBatch(command); break;
    case EditorCommand::Kind::PasteShapes: applyPasteShapes(command); break;
    case EditorCommand::Kind::InsertText: applyInsertText(command); break;
    case EditorCommand::Kind::SetTextContent: applySetTextContent(command); break;
  }
}

}  // namespace donner::editor
