#include "donner/editor/StructuredCssEdit.h"

#include <algorithm>
#include <ranges>
#include <span>
#include <vector>

#include "donner/base/xml/XMLDocument.h"
#include "donner/base/xml/XMLEscape.h"
#include "donner/base/xml/XMLTokenizer.h"
#include "donner/css/Declaration.h"
#include "donner/css/parser/DeclarationListParser.h"
#include "donner/css/parser/RuleParser.h"
#include "donner/editor/DocumentSyncController.h"
#include "donner/editor/EditorApp.h"
#include "donner/editor/SourceSync.h"
#include "donner/editor/TextEditor.h"
#include "donner/editor/UndoTimeline.h"
#include "donner/svg/SVGStyleQuery.h"

namespace donner::editor {
namespace {

bool MatchesDocumentSource(std::string_view editor, std::string_view document) {
  // TextBuffer omits one final LF when loading text. The two views must still address
  // identical bytes everywhere before that terminator.
  if (editor.size() < document.size()) {
    std::swap(editor, document);
  }
  return editor == document ||
         (editor.ends_with('\n') && editor.substr(0, editor.size() - 1) == document);
}

std::optional<SourceByteRange> ByteRange(const std::optional<SourceRange>& range,
                                         std::size_t sourceBytes) {
  if (!range || !range->start.offset || !range->end.offset ||
      *range->start.offset > *range->end.offset || *range->end.offset > sourceBytes) {
    return std::nullopt;
  }
  return SourceByteRange{*range->start.offset, *range->end.offset};
}

bool Contains(SourceByteRange range, std::size_t offset) {
  return range.start <= offset && offset < range.end;
}

bool AppendDecoded(std::string& destination, std::string_view decoded,
                   const std::optional<SourceRange>& range, char suffix = '\0') {
  const auto offsets = ByteRange(range, decoded.size());
  if (!offsets) {
    return false;
  }
  destination = decoded.substr(offsets->start, offsets->end - offsets->start);
  if (suffix) {
    destination += suffix;
  }
  return true;
}

StructuredCssSourceEncoding ClassifyEmbeddedCData(std::string_view raw, std::size_t relStart,
                                                  std::size_t relEnd) {
  bool cdata = false;
  bool partialCData = false;
  xml::Tokenize(raw, [&](const xml::XMLToken& token) {
    if (token.type != xml::XMLTokenType::CData) {
      return;
    }
    const auto range = ByteRange(token.range, raw.size());
    if (!range) {
      return;
    }
    if (range->start <= relStart && relEnd <= range->end) {
      cdata = true;
    } else if (range->start < relEnd && relStart < range->end) {
      partialCData = true;
    }
  });
  if (partialCData) {
    return StructuredCssSourceEncoding::Unmapped;
  }
  return cdata ? StructuredCssSourceEncoding::CData : StructuredCssSourceEncoding::Text;
}

StructuredCssSourceEncoding EmbeddedEncoding(const svg::SVGStyleElement& stylesheet,
                                             std::string_view source, SourceByteRange item) {
  const auto node = xml::XMLNode::TryCast(stylesheet.entityHandle());
  const auto owner = node ? ByteRange(node->getNodeLocation(), source.size()) : std::nullopt;
  if (!owner || item.start < owner->start || item.end > owner->end) {
    return StructuredCssSourceEncoding::Unmapped;
  }
  const auto raw = source.substr(owner->start, owner->end - owner->start);
  return ClassifyEmbeddedCData(raw, item.start - owner->start, item.end - owner->start);
}

std::optional<SourceRange> IncludeDecodedSemicolon(const std::optional<SourceRange>& authored,
                                                   std::string_view decoded) {
  if (!authored || !authored->end.offset) {
    return std::nullopt;
  }
  const auto end = *authored->end.offset;
  if (end >= decoded.size() || decoded[end] != ';') {
    return std::nullopt;
  }
  return SourceRange{authored->start, FileOffset::Offset(end + 1)};
}

template <typename Mapper>
void AddDeclarationTarget(const css::Declaration& declaration, std::string_view decoded,
                          std::size_t offset, StructuredCssTarget& target, Mapper map) {
  const auto authored = declaration.authoredDeclarationRange();
  const auto extent = map(authored);
  if (!extent) {
    return;
  }
  const auto withSemicolon = map(IncludeDecodedSemicolon(authored, decoded));
  const SourceByteRange removable = withSemicolon.value_or(*extent);
  target.declarationNeedsSeparator = !withSemicolon;
  if (Contains(removable, offset)) {
    target.declarationIncludesSemicolon = withSemicolon.has_value();
    const char semicolon = target.declarationIncludesSemicolon ? ';' : '\0';
    if (!AppendDecoded(target.decodedMoveText, decoded, declaration.authoredDeclarationRange(),
                       semicolon)) {
      target.encoding = StructuredCssSourceEncoding::Unmapped;
    }
    target.declaration = removable;
    target.name = map(declaration.authoredNameRange());
    target.value = map(declaration.authoredValueRange());
    target.priority = map(declaration.authoredPriorityRange());
  }
}

bool IsCssTrivia(std::string_view text);

std::size_t StartAfterLastSemicolon(const css::SimpleBlock& block, std::size_t bodyStart) {
  for (const auto& value : block.values | std::views::reverse) {
    if (value.isToken<css::Token::Semicolon>()) {
      const auto& token = std::get<css::Token>(value.value);
      return *token.offset().offset + token.sourceByteLength();
    }
  }
  return bodyStart;
}

std::optional<std::size_t> EmbeddedBodyStart(const css::SimpleBlock& block, std::size_t cssSize) {
  if (block.closedAtEof || !block.sourceOffset.offset || block.sourceByteLength < 2) {
    return std::nullopt;
  }
  const auto start = *block.sourceOffset.offset;
  return start + block.sourceByteLength == cssSize ? std::optional(start + 1) : std::nullopt;
}

template <typename Mapper>
void PrepareEmbeddedDeclarationInsertion(std::string_view css, std::size_t offset,
                                         const svg::SVGStylesheetRule& rule,
                                         StructuredCssTarget& target, Mapper map) {
  const auto parsed = css::parser::RuleParser::ParseRule(css);
  const auto* qualified = parsed ? std::get_if<css::QualifiedRule>(&parsed->value) : nullptr;
  const auto start = qualified ? EmbeddedBodyStart(qualified->block, css.size()) : std::nullopt;
  if (!start) {
    return;
  }
  const auto tail = StartAfterLastSemicolon(qualified->block, *start);
  const auto closingBrace = css.size() - 1;
  if (tail > closingBrace) {
    return;
  }
  const auto finalDeclaration = rule.declarations.empty()
                                    ? std::nullopt
                                    : rule.declarations.back().declaration.sourceOffset.offset;
  // The declaration parser can discard tokens after the last delimiter. If it retained a
  // declaration there, finish it at the outer closing brace; otherwise preserve the trailing
  // tokens by inserting before them.
  target.declarationNeedsSeparator = finalDeclaration && *finalDeclaration >= offset + tail;
  const bool beforeTail =
      !target.declarationNeedsSeparator && !IsCssTrivia(css.substr(tail, closingBrace - tail));
  const auto point = FileOffset::Offset(offset + (beforeTail ? tail : closingBrace));
  target.insertDeclaration = map(SourceRange{point, point});
  target.declarationInsertionBeforeTail = beforeTail;
}

void AddEmbeddedDeclarationTargets(const svg::SVGStylesheetRule& rule, std::string_view source,
                                   std::size_t offset, StructuredCssTarget& target,
                                   bool prepareInsertion) {
  if (!rule.stylesheetElement) {
    return;
  }
  const auto map = [&](const std::optional<SourceRange>& range) -> std::optional<SourceByteRange> {
    return range ? ByteRange(svg::MapStylesheetSourceRange(*rule.stylesheetElement, *range),
                             source.size())
                 : std::nullopt;
  };
  const auto decoded = rule.stylesheetElement->textContent();
  for (const auto& entry : rule.declarations) {
    AddDeclarationTarget(entry.declaration, decoded, offset, target, map);
  }
  if (!prepareInsertion) {
    return;
  }
  const auto cssRange = ByteRange(rule.ruleCssRange, decoded.size());
  if (!cssRange) {
    return;
  }
  const std::string_view css =
      std::string_view(decoded).substr(cssRange->start, cssRange->end - cssRange->start);
  PrepareEmbeddedDeclarationInsertion(css, cssRange->start, rule, target, map);
}

std::optional<StructuredCssTarget> MakeEmbeddedTarget(const svg::SVGStylesheetRule& stylesheetRule,
                                                      std::string_view source, std::size_t offset,
                                                      std::uint64_t generation,
                                                      std::uint64_t sourceVersion,
                                                      bool prepareInsertion) {
  const auto rule = ByteRange(stylesheetRule.ruleSourceRange, source.size());
  const auto selector = ByteRange(stylesheetRule.selectorSourceRange, source.size());
  if (!rule || !selector || stylesheetRule.blockClosedAtEof || !Contains(*rule, offset)) {
    return std::nullopt;
  }
  StructuredCssTarget target{.rule = *rule,
                             .selector = *selector,
                             .selectionOffset = offset,
                             .generation = generation,
                             .sourceVersion = sourceVersion};
  if (stylesheetRule.stylesheetElement) {
    if (AppendDecoded(target.decodedMoveText, stylesheetRule.stylesheetElement->textContent(),
                      stylesheetRule.ruleCssRange)) {
      target.encoding = EmbeddedEncoding(*stylesheetRule.stylesheetElement, source, *rule);
    }
  }
  AddEmbeddedDeclarationTargets(stylesheetRule, source, offset, target, prepareInsertion);
  return target;
}

template <typename Mapper>
bool InsertBeforeDiscardedCss(std::string_view value, std::size_t start,
                              StructuredCssTarget& target, Mapper map) {
  if (IsCssTrivia(value.substr(start))) {
    return true;
  }
  const auto point = FileOffset::Offset(start);
  const auto insertion = map(SourceRange{point, point});
  if (!insertion) {
    return false;
  }
  target.insertDeclaration = *insertion;
  target.declarationInsertionBeforeTail = true;
  target.declarationNeedsSeparator = false;
  return true;
}

template <typename Mapper>
void PrepareRecoveredDeclarationMove(const css::Declaration& declaration, std::string_view spelling,
                                     const css::StyleDeclarationEofClosure& closure,
                                     StructuredCssTarget& target, Mapper map) {
  const auto start = declaration.sourceOffset;
  const auto end = FileOffset::Offset(*start.offset + spelling.size());
  const auto span = map(SourceRange{start, end});
  if (!span || span->end != target.rule.end || !Contains(*span, target.selectionOffset)) {
    return;
  }
  // A recovered value can lack an authored end. The declaration-list parser still supplies
  // the complete spelling, so the move can consume the recovered tail at its mapped XML range.
  target.name = map(declaration.authoredNameRange());
  if (closure.removeTrailingEscape) {
    spelling.remove_suffix(1);
  }
  target.declaration = *span;
  target.decodedMoveText.assign(spelling);
  target.decodedMoveText += closure.suffix;
  target.declarationClosedForMove = true;
}

template <typename Mapper>
bool PrepareInlineDeclarationInsertion(const css::Declaration& last, std::string_view spelling,
                                       std::string_view value, StructuredCssTarget& target,
                                       Mapper map) {
  const std::size_t end = *last.sourceOffset.offset + spelling.size();
  if (end < value.size()) {
    // The retained spelling is bounded by an actual declaration-list semicolon.
    return InsertBeforeDiscardedCss(value, end + 1, target, map);
  }
  // The final spelling excludes an explicit semicolon. A recovered value may lack a mapped
  // authored range, so use the parser's terminator instead of the selected declaration's range.
  target.declarationNeedsSeparator = true;
  const auto closure = css::closeStyleDeclarationAtEof(last, spelling);
  if (closure.suffix.empty()) {
    return true;
  }
  if (closure.removeTrailingEscape) {
    const auto escape =
        map(SourceRange{FileOffset::Offset(value.size() - 1), FileOffset::Offset(value.size())});
    if (!escape || escape->end != target.rule.end) {
      return false;
    }
    target.insertDeclaration = *escape;
  }
  const auto encoded = xml::EscapeAttributeValue(closure.suffix, target.attributeQuote);
  if (!encoded) {
    return false;
  }
  target.declarationInsertionPrefix = *encoded;
  PrepareRecoveredDeclarationMove(last, spelling, closure, target, map);
  return true;
}

std::optional<StructuredCssTarget> FindInlineTarget(const svg::SVGDocument& document,
                                                    std::string_view source, std::size_t offset,
                                                    std::uint64_t generation) {
  const auto attribute = document.xmlDocument().attributeAtSourceOffset(offset);
  if (!attribute || attribute->name != xml::XMLQualifiedNameRef("style")) {
    return std::nullopt;
  }
  const auto valueRange = ByteRange(attribute->valueLocation, source.size());
  const auto value = attribute->node.getAttribute(attribute->name);
  if (!valueRange || !value) {
    return std::nullopt;
  }
  css::parser::DeclarationListParser::SecurityStats stats;
  std::vector<std::string_view> authoredSpellings;
  const auto declarations =
      css::parser::DeclarationListParser::ParseOnlyDeclarations(*value, &stats, &authoredSpellings);
  if (stats.rejected) {
    return std::nullopt;
  }
  StructuredCssTarget target{.rule = *valueRange,
                             .insertDeclaration = SourceByteRange{valueRange->end, valueRange->end},
                             .encoding = StructuredCssSourceEncoding::Attribute,
                             .attributeQuote = attribute->quote,
                             .inlineStyle = true,
                             .selectionOffset = offset,
                             .generation = generation,
                             .sourceVersion = document.sourceVersion()};
  const auto map = [&](const std::optional<SourceRange>& range) -> std::optional<SourceByteRange> {
    return range ? ByteRange(attribute->node.mapDecodedAttributeRange(attribute->name, *range),
                             source.size())
                 : std::nullopt;
  };
  for (const auto& declaration : declarations) {
    AddDeclarationTarget(declaration, *value, offset, target, map);
  }
  const bool insertionReady =
      declarations.empty()
          ? InsertBeforeDiscardedCss(*value, 0, target, map)
          : PrepareInlineDeclarationInsertion(declarations.back(), authoredSpellings.back(), *value,
                                              target, map);
  if (!insertionReady) {
    return std::nullopt;
  }
  return target;
}

struct CssReplacement {
  SourceByteRange range;
  std::string bytes;
};

std::optional<SourceByteRange> ReplacementExtent(const StructuredCssTarget& target,
                                                 StructuredCssOperation operation) {
  switch (operation) {
    case StructuredCssOperation::ReplaceSelector: return target.selector;
    case StructuredCssOperation::ReplaceName: return target.name;
    case StructuredCssOperation::ReplaceValue: return target.value;
    case StructuredCssOperation::RemoveDeclaration: return target.declaration;
    case StructuredCssOperation::RemoveRule: return target.rule;
    case StructuredCssOperation::RemoveImportant: return target.priority;
    default: return std::nullopt;
  }
}

bool AllowsEdit(const StructuredCssTarget& target, StructuredCssOperation operation) {
  using Operation = StructuredCssOperation;
  return !target.inlineStyle ||
         (operation != Operation::ReplaceSelector && operation != Operation::RemoveRule &&
          operation != Operation::InsertRule);
}

bool IsCDataContent(std::string_view text);

std::optional<RcString> EncodeCssForTarget(const StructuredCssTarget& target,
                                           std::string_view css) {
  using Encoding = StructuredCssSourceEncoding;
  switch (target.encoding) {
    case Encoding::Attribute: return xml::EscapeAttributeValue(css, target.attributeQuote);
    case Encoding::Text: return xml::EscapeTextContent(css);
    case Encoding::CData: return IsCDataContent(css) ? std::optional(RcString(css)) : std::nullopt;
    case Encoding::Unmapped: return std::nullopt;
  }
  return std::nullopt;
}

std::optional<CssReplacement> InsertDeclaration(const StructuredCssTarget& target,
                                                std::string_view replacement) {
  if (!target.insertDeclaration) {
    return std::nullopt;
  }
  const auto encoded = EncodeCssForTarget(target, replacement);
  if (!encoded) {
    return std::nullopt;
  }
  const bool beforeTail = target.declarationInsertionBeforeTail;
  std::string bytes = target.declarationInsertionPrefix;
  if (target.declarationNeedsSeparator) {
    bytes += "; ";
  } else if (!beforeTail || target.insertDeclaration->start != target.rule.start) {
    bytes += ' ';
  }
  bytes.append(*encoded);
  if (beforeTail && !replacement.ends_with(';')) {
    bytes += ';';
  }
  return CssReplacement{*target.insertDeclaration, std::move(bytes)};
}

std::optional<CssReplacement> ReplaceEncodedExtent(const StructuredCssTarget& target,
                                                   StructuredCssOperation operation,
                                                   std::string_view replacement) {
  const auto range = ReplacementExtent(target, operation);
  const auto encoded = range ? EncodeCssForTarget(target, replacement) : std::nullopt;
  return encoded ? std::optional(CssReplacement{*range, std::string(*encoded)}) : std::nullopt;
}

std::optional<CssReplacement> InsertEncodedRule(const StructuredCssTarget& target,
                                                std::string_view replacement) {
  const auto encoded = EncodeCssForTarget(target, replacement);
  return encoded ? std::optional(CssReplacement{{target.rule.end, target.rule.end},
                                                "\n" + std::string(*encoded)})
                 : std::nullopt;
}

bool IsRemovalOperation(StructuredCssOperation operation) {
  return operation == StructuredCssOperation::RemoveDeclaration ||
         operation == StructuredCssOperation::RemoveRule ||
         operation == StructuredCssOperation::RemoveImportant;
}

std::optional<CssReplacement> AddImportantReplacement(const StructuredCssTarget& target) {
  if (target.priority || !target.value ||
      target.encoding == StructuredCssSourceEncoding::Unmapped) {
    return std::nullopt;
  }
  return CssReplacement{{target.value->end, target.value->end}, " !important"};
}

std::optional<CssReplacement> MakeReplacement(const StructuredCssTarget& target,
                                              StructuredCssOperation operation,
                                              std::string_view replacement) {
  using Operation = StructuredCssOperation;
  if (!AllowsEdit(target, operation)) {
    return std::nullopt;
  }
  if (operation == Operation::AddImportant) {
    return AddImportantReplacement(target);
  }
  if (operation == Operation::InsertDeclaration) {
    return InsertDeclaration(target, replacement);
  }
  if (operation == Operation::InsertRule) {
    return InsertEncodedRule(target, replacement);
  }
  if (IsRemovalOperation(operation)) {
    const auto range = ReplacementExtent(target, operation);
    return range ? std::optional(CssReplacement{*range, std::string()}) : std::nullopt;
  }
  return ReplaceEncodedExtent(target, operation, replacement);
}

bool IsCurrent(EditorApp& app, std::string_view source, const StructuredCssTarget& target) {
  return FindStructuredCssTarget(app, source, target.selectionOffset) == target;
}

std::optional<std::vector<SourceEditIntent>> BuildReplacementIntents(
    std::string_view source, std::span<const CssReplacement> edits) {
  std::vector<SourceEditIntent> intents;
  intents.reserve(edits.size());
  bool changesSource = false;
  for (std::size_t i = 0; i < edits.size(); ++i) {
    const CssReplacement& edit = edits[i];
    if (edit.range.start > edit.range.end || edit.range.end > source.size()) {
      return std::nullopt;
    }
    if (i > 0 && edit.range.start < edits[i - 1].range.end) {
      return std::nullopt;
    }
    if (source.substr(edit.range.start, edit.range.end - edit.range.start) != edit.bytes) {
      changesSource = true;
    }
    intents.push_back(SourceEditIntent{.offset = edit.range.start,
                                       .removedLength = edit.range.end - edit.range.start,
                                       .replacement = edit.bytes});
  }
  if (!changesSource) {
    return std::nullopt;
  }
  return intents;
}

bool ApplyReplacements(EditorApp& app, DocumentSyncController& sync, TextEditor& editor,
                       std::string_view source, std::span<const CssReplacement> edits,
                       std::uint64_t sourceVersion) {
  if (edits.empty() || editor.hasPendingSourceEditIntents() || sync.hasPendingSourceTextSync()) {
    return false;
  }
  const std::optional<std::vector<SourceEditIntent>> intents =
      BuildReplacementIntents(source, edits);
  if (!intents.has_value()) {
    return false;
  }
  const auto& document = app.document().document();
  auto before = captureDocumentSourceSnapshot(document.svgElement(), document.source());
  const auto deltas = CommitStructuredSourceEdits(app, *intents, sourceVersion);
  if (!deltas) {
    return false;
  }
  const auto& committed = app.document().document();
  auto after = captureDocumentSourceSnapshot(committed.svgElement(), committed.source());
  app.undoTimeline().record("Edit CSS", std::move(before), std::move(after));
  std::ignore = sync.mirrorSourceDeltas(app, editor, *deltas);
  return true;
}

bool ApplyReplacement(EditorApp& app, DocumentSyncController& sync, TextEditor& editor,
                      std::string_view source, const CssReplacement& edit,
                      std::uint64_t sourceVersion) {
  const CssReplacement single[1] = {edit};
  return ApplyReplacements(app, sync, editor, source, single, sourceVersion);
}

bool IsCssTrivia(std::string_view text) {
  while (!text.empty()) {
    if (const auto first = text.find_first_not_of(" \t\r\n\f"); first != std::string_view::npos) {
      text.remove_prefix(first);
    } else {
      return true;
    }
    if (!text.starts_with("/*")) {
      return false;
    }
    const auto end = text.find("*/", 2);
    if (end == std::string_view::npos) {
      return false;
    }
    text.remove_prefix(end + 2);
  }
  return true;
}

std::string_view Slice(std::string_view source, SourceByteRange range) {
  return source.substr(range.start, range.end - range.start);
}

bool Overlap(SourceByteRange first, SourceByteRange second) {
  return first.start < second.end && second.start < first.end;
}

bool IsCDataContent(std::string_view bytes) {
  if (bytes.find(']') == std::string_view::npos) {
    return true;
  }
  std::string wrapped = "<![CDATA[";
  wrapped += bytes;
  wrapped += "]]>";
  bool complete = false;
  xml::Tokenize(wrapped, [&](const xml::XMLToken& token) {
    complete |= token.type == xml::XMLTokenType::CData && token.range.start.offset == 0 &&
                token.range.end.offset == wrapped.size();
  });
  return complete;
}

bool SameEncoding(const StructuredCssTarget& from, const StructuredCssTarget& destination) {
  return from.encoding == destination.encoding && from.attributeQuote == destination.attributeQuote;
}

std::optional<RcString> EncodeMovedCss(const StructuredCssTarget& from,
                                       const StructuredCssTarget& destination,
                                       std::string_view original) {
  using Encoding = StructuredCssSourceEncoding;
  if (from.encoding == Encoding::Unmapped || destination.encoding == Encoding::Unmapped) {
    return std::nullopt;
  }
  if (SameEncoding(from, destination) && !from.declarationClosedForMove) {
    return RcString(original);
  }
  return EncodeCssForTarget(destination, from.decodedMoveText);
}

SourceByteRange Between(SourceByteRange first, SourceByteRange second) {
  return first.start < second.start ? SourceByteRange{first.end, second.start}
                                    : SourceByteRange{second.end, first.start};
}

CssReplacement SwapAdjacent(std::string_view source, SourceByteRange item, SourceByteRange anchor,
                            SourceByteRange gap) {
  const auto left = item.start < anchor.start ? item : anchor;
  const auto right = item.start < anchor.start ? anchor : item;
  std::string bytes(Slice(source, right));
  bytes += Slice(source, gap);
  bytes += Slice(source, left);
  return {{left.start, right.end}, std::move(bytes)};
}

std::optional<SourceByteRange> EnclosingElementRangeIfWholeTextRemoved(
    const svg::SVGDocument& document, std::string_view source, SourceByteRange from) {
  return document.withReadAccess([&](svg::DocumentReadAccess&) -> std::optional<SourceByteRange> {
    const std::optional<xml::XMLNode> node = document.xmlDocument().nodeAtSourceOffset(from.start);
    if (!node.has_value()) {
      return std::nullopt;
    }
    const bool isData = node->type() == xml::XMLNode::Type::Data;
    const std::optional<SourceByteRange> textRange =
        ByteRange(isData ? node->getNodeLocation() : node->getValueLocation(), source.size());
    if (!textRange.has_value() || textRange->start != from.start || textRange->end != from.end) {
      return std::nullopt;
    }
    const std::optional<xml::XMLNode> owner = isData ? node->parentElement() : node;
    if (!owner.has_value() || owner->type() != xml::XMLNode::Type::Element) {
      return std::nullopt;
    }
    return ByteRange(owner->getNodeLocation(), source.size());
  });
}

CssReplacement MakeCutReplacement(const svg::SVGDocument& document, std::string_view source,
                                  SourceByteRange from) {
  const std::optional<SourceByteRange> ownerRange =
      EnclosingElementRangeIfWholeTextRemoved(document, source, from);
  if (!ownerRange.has_value() || ownerRange->start >= from.start || ownerRange->end <= from.end) {
    return CssReplacement{from, std::string()};
  }
  std::string bytes(source.substr(ownerRange->start, from.start - ownerRange->start));
  bytes.append(source.substr(from.end, ownerRange->end - from.end));
  return CssReplacement{*ownerRange, std::move(bytes)};
}

std::vector<CssReplacement> CutAndInsert(const svg::SVGDocument& document, std::string_view source,
                                         SourceByteRange from, SourceByteRange insertion,
                                         std::string bytes) {
  CssReplacement cut = MakeCutReplacement(document, source, from);
  if (insertion.start < cut.range.start) {
    return {CssReplacement{insertion, std::move(bytes)}, std::move(cut)};
  }
  return {std::move(cut), CssReplacement{insertion, std::move(bytes)}};
}

std::string TransferSeparator(std::string_view source, SourceByteRange destination) {
  const auto newline = source.rfind('\n', destination.start);
  if (newline == std::string_view::npos) {
    return " ";
  }
  const auto indentation = source.substr(newline + 1, destination.start - newline - 1);
  if (indentation.find_first_not_of(" \t") != std::string_view::npos) {
    return " ";
  }
  return "\n" + std::string(indentation);
}

std::string TransferText(std::string_view source, std::string_view moved, SourceByteRange to,
                         const StructuredCssTarget& from, const StructuredCssTarget& destination,
                         bool after) {
  const bool declaration = from.declaration.has_value();
  const auto separator = TransferSeparator(source, to);
  std::string bytes;
  if (after) {
    if (destination.declarationClosedForMove) {
      bytes = destination.declarationInsertionPrefix;
    }
    if (declaration && !destination.declarationIncludesSemicolon) {
      bytes += ';';
    }
    bytes += separator;
  }
  bytes += moved;
  if (declaration && !from.declarationIncludesSemicolon) {
    bytes += ';';
  }
  if (!after) {
    bytes += separator;
  }
  return bytes;
}

std::vector<CssReplacement> PlanTransfer(const svg::SVGDocument& document, std::string_view source,
                                         const StructuredCssTarget& from,
                                         const StructuredCssTarget& destination,
                                         SourceByteRange item, SourceByteRange anchor,
                                         SourceByteRange insertion, bool after) {
  const auto encoded = EncodeMovedCss(from, destination, Slice(source, item));
  if (!encoded) {
    return {};
  }
  const auto gap = Between(item, anchor);
  const bool adjacent = IsCssTrivia(Slice(source, gap));
  if (adjacent && after == (item.start > anchor.start)) {
    return {};
  }
  const bool declaration = from.declaration.has_value();
  if (adjacent && SameEncoding(from, destination) &&
      (!declaration ||
       (from.declarationIncludesSemicolon && destination.declarationIncludesSemicolon))) {
    return {SwapAdjacent(source, item, anchor, gap)};
  }
  std::string bytes = TransferText(source, *encoded, anchor, from, destination, after);
  return CutAndInsert(document, source, item, insertion, std::move(bytes));
}

bool CompatibleMoveTargets(const StructuredCssTarget& from, const StructuredCssTarget& to) {
  return from.declaration.has_value() == to.declaration.has_value() &&
         (from.declaration || (!from.inlineStyle && !to.inlineStyle));
}

std::vector<CssReplacement> PlanMove(EditorApp& app, std::string_view source,
                                     const StructuredCssTarget& from,
                                     const StructuredCssTarget& destination, bool after) {
  if (!IsCurrent(app, source, from) || !IsCurrent(app, source, destination) ||
      !CompatibleMoveTargets(from, destination)) {
    return {};
  }
  const auto item = from.declaration.value_or(from.rule);
  const auto anchor = destination.declaration.value_or(destination.rule);
  if (Overlap(item, anchor)) {
    return {};
  }
  const auto position = after ? anchor.end : anchor.start;
  const SourceByteRange insertion = after && destination.declarationClosedForMove
                                        ? *destination.insertDeclaration
                                        : SourceByteRange{position, position};
  if (position == item.start || position == item.end) {
    return {};
  }
  return PlanTransfer(app.document().document(), source, from, destination, item, anchor, insertion,
                      after);
}

std::optional<StructuredCssTarget> FindStructuredCssTargetInternal(EditorApp& app,
                                                                   std::string_view source,
                                                                   std::size_t offset,
                                                                   bool prepareInsertion) {
  if (offset >= source.size() || !app.hasDocument() || !app.structuredEditingEnabled() ||
      app.document().hasPendingMutations()) {
    return std::nullopt;
  }
  const auto& document = app.document().document();
  const auto access = document.tryReadAccess();
  if (!access || !MatchesDocumentSource(source, document.source())) {
    return std::nullopt;
  }
  const auto generation = app.document().documentGeneration();
  const auto stylesheetRule = svg::CollectStylesheetRuleAtSourceOffset(document, offset);
  if (!stylesheetRule) {
    return FindInlineTarget(document, source, offset, generation);
  }
  return MakeEmbeddedTarget(*stylesheetRule, source, offset, generation, document.sourceVersion(),
                            prepareInsertion);
}

std::optional<StructuredCssTarget> PrepareDeclarationInsertion(EditorApp& app,
                                                               std::string_view source,
                                                               const StructuredCssTarget& target) {
  auto prepared = FindStructuredCssTargetInternal(app, source, target.selectionOffset,
                                                  /*prepareInsertion=*/true);
  if (!prepared || prepared->generation != target.generation ||
      prepared->sourceVersion != target.sourceVersion || prepared->rule != target.rule ||
      !prepared->insertDeclaration) {
    return std::nullopt;
  }
  return prepared;
}

}  // namespace

std::optional<StructuredCssTarget> FindStructuredCssTarget(EditorApp& app, std::string_view source,
                                                           std::size_t offset) {
  return FindStructuredCssTargetInternal(app, source, offset, /*prepareInsertion=*/false);
}

bool CanInsertStructuredCssDeclaration(EditorApp& app, std::string_view source,
                                       const StructuredCssTarget& target) {
  return PrepareDeclarationInsertion(app, source, target).has_value();
}

bool ApplyStructuredCssEdit(EditorApp& app, DocumentSyncController& sync, TextEditor& editor,
                            const StructuredCssTarget& target, StructuredCssOperation operation,
                            std::string_view replacement) {
  const std::string source = editor.getText();
  if (!IsCurrent(app, source, target)) {
    return false;
  }
  if (operation == StructuredCssOperation::InsertDeclaration && !target.inlineStyle) {
    // Only the add action needs the parsed body. Selection and gutter drag use the cached ranges.
    const auto prepared = PrepareDeclarationInsertion(app, source, target);
    const auto edit = prepared ? MakeReplacement(*prepared, operation, replacement) : std::nullopt;
    return edit && ApplyReplacement(app, sync, editor, source, *edit, target.sourceVersion);
  }
  const auto edit = MakeReplacement(target, operation, replacement);
  return edit && ApplyReplacement(app, sync, editor, source, *edit, target.sourceVersion);
}

bool CanMoveStructuredCss(EditorApp& app, std::string_view source, const StructuredCssTarget& from,
                          const StructuredCssTarget& destination, bool after) {
  return !PlanMove(app, source, from, destination, after).empty();
}

bool MoveStructuredCss(EditorApp& app, DocumentSyncController& sync, TextEditor& editor,
                       const StructuredCssTarget& from, const StructuredCssTarget& destination,
                       bool after) {
  const std::string source = editor.getText();
  const auto edits = PlanMove(app, source, from, destination, after);
  return !edits.empty() && ApplyReplacements(app, sync, editor, source, edits, from.sourceVersion);
}

}  // namespace donner::editor
