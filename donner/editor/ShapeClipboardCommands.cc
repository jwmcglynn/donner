#include "donner/editor/ShapeClipboardCommands.h"

#include <algorithm>
#include <limits>
#include <map>
#include <string>
#include <string_view>
#include <tuple>
#include <unordered_set>
#include <utility>
#include <vector>

#include "donner/base/FileOffset.h"
#include "donner/base/StringUtils.h"
#include "donner/base/Utils.h"
#include "donner/base/VectorMap.h"
#include "donner/base/VectorSet.h"
#include "donner/base/xml/XMLNode.h"
#include "donner/base/xml/XMLParser.h"
#include "donner/base/xml/XMLWriter.h"
#include "donner/css/Serialize.h"
#include "donner/css/Token.h"
#include "donner/css/parser/StylesheetParser.h"
#include "donner/css/parser/details/Tokenizer.h"
#include "donner/editor/AnimatedHrefReference.h"
#include "donner/editor/EditorParseOptions.h"
#include "donner/svg/ElementFactory.h"
#include "donner/svg/SVGAnimationQuery.h"
#include "donner/svg/SVGGElement.h"
#include "donner/svg/SVGGeometryElement.h"
#include "donner/svg/SVGStyleQuery.h"
#include "donner/svg/SVGUnknownElement.h"
#include "donner/svg/graph/Reference.h"
#include "donner/svg/properties/PropertyRegistry.h"

namespace donner::editor {

namespace {

/// Resolve a FileOffset against \p source to an absolute byte offset.
std::optional<std::size_t> ResolveFileOffset(std::string_view source, const FileOffset& offset) {
  const FileOffset resolved = offset.resolveOffset(source);
  if (!resolved.offset.has_value()) {
    return std::nullopt;
  }
  return std::min(*resolved.offset, source.size());
}

/// Half-open `[start, end)` byte range of \p element's serialized node in
/// \p source, or std::nullopt if the element has no source mapping.
std::optional<std::pair<std::size_t, std::size_t>> elementSourceRange(
    const svg::SVGElement& element, std::string_view source) {
  return element.withReadAccess(
      [source](svg::DocumentReadAccess&,
               EntityHandle handle) -> std::optional<std::pair<std::size_t, std::size_t>> {
        auto xmlNode = xml::XMLNode::TryCast(handle);
        if (!xmlNode.has_value()) {
          return std::nullopt;
        }
        auto range = xmlNode->getNodeLocation();
        if (!range.has_value()) {
          return std::nullopt;
        }
        const std::optional<std::size_t> start = ResolveFileOffset(source, range->start);
        const std::optional<std::size_t> end = ResolveFileOffset(source, range->end);
        if (!start.has_value() || !end.has_value() || *end <= *start) {
          return std::nullopt;
        }
        return std::make_pair(*start, *end);
      });
}

/// A set of element ids with constant-time lookup, for document-sized id sets.
using IdSet = std::unordered_set<std::string>;

using StyleSnapshotMap = std::map<Entity, std::string>;

constexpr std::size_t kMaximumStyleSnapshotElements = 32 * 1024;
constexpr std::size_t kMaximumStyleSnapshotBytes = 4 * 1024 * 1024;
constexpr std::string_view kStyleSnapshotRefusal =
    "Copy refused: matching stylesheet rules exceed the safe snapshot limit.";

void SetStyleSnapshotRefusal(std::string* refusalReason) {
  if (refusalReason != nullptr) {
    *refusalReason = std::string(kStyleSnapshotRefusal);
  }
}

struct SelectorRenameScope {
  const IdSet& ids;
  const IdSet& changedAttributes;
  bool sheetIsCopied;
};

IdSet ChangedReferenceAttributes(std::span<const svg::SVGElement> elements, const IdSet& ids);

bool AttributeSelectorReferencesCopiedId(const css::AttributeSelector& attribute,
                                         const SelectorRenameScope& scope) {
  if (!attribute.matcher) {
    return false;
  }
  if (attribute.name.name.name != "id") {
    // The copier also rewrites href, url(...) and SMIL timing references. A selector
    // matching the original value can stop styling the copy even without an ID selector.
    return scope.changedAttributes.contains(attribute.name.name.name.str());
  }
  // Exact case-sensitive selectors can be attributed to one copied id. Other id-value matchers
  // are conservatively at risk; a bare `[id]` remains true after a rename.
  return attribute.matcher->op != css::AttrMatcher::Eq || attribute.matcher->caseInsensitive ||
         scope.ids.contains(attribute.matcher->value.str());
}

bool SelectorReferencesCopiedId(const css::ComplexSelector& selector,
                                const SelectorRenameScope& scope);

bool SimpleSelectorReferencesCopiedId(const css::CompoundSelector::Entry& simple,
                                      const SelectorRenameScope& scope) {
  if (const auto* id = std::get_if<css::IdSelector>(&simple)) {
    return !scope.sheetIsCopied && scope.ids.contains(id->name.str());
  }
  if (const auto* attribute = std::get_if<css::AttributeSelector>(&simple)) {
    return AttributeSelectorReferencesCopiedId(*attribute, scope);
  }
  const auto* pseudo = std::get_if<css::PseudoClassSelector>(&simple);
  return pseudo != nullptr && pseudo->selector &&
         std::ranges::any_of(pseudo->selector->entries, [&](const css::ComplexSelector& nested) {
           return SelectorReferencesCopiedId(nested, scope);
         });
}

bool SelectorReferencesCopiedId(const css::ComplexSelector& selector,
                                const SelectorRenameScope& scope) {
  return std::ranges::any_of(selector.entries, [&](const auto& complexEntry) {
    return std::ranges::any_of(complexEntry.compoundSelector.entries, [&](const auto& simple) {
      return SimpleSelectorReferencesCopiedId(simple, scope);
    });
  });
}

bool GatherSnapshotElements(const svg::SVGElement& root, IdSet& copiedIds, VectorSet<Entity>& seen,
                            std::vector<svg::SVGElement>& elements) {
  if (!seen.insert(root.entityHandle().entity())) {
    return true;
  }
  if (elements.size() >= kMaximumStyleSnapshotElements) {
    return false;
  }
  elements.push_back(root);
  if (const RcString id = root.id(); !id.empty()) {
    copiedIds.insert(id.str());
  }
  for (auto child = root.firstChild(); child; child = child->nextSibling()) {
    if (!GatherSnapshotElements(*child, copiedIds, seen, elements)) {
      return false;
    }
  }
  return true;
}

bool DeclarationOverlaps(const svg::SVGMatchedStyleDeclaration& declaration,
                         const VectorSet<RcString>& properties) {
  return std::ranges::any_of(declaration.affectedProperties,
                             [&](const RcString& name) { return properties.contains(name); });
}

struct RankedStyleDeclaration {
  css::Specificity specificity;
  std::size_t scanOrder = 0;
  const css::Declaration* declaration = nullptr;
};

bool RankedStyleDeclarationLess(const RankedStyleDeclaration& lhs,
                                const RankedStyleDeclaration& rhs) {
  if (lhs.specificity != rhs.specificity) {
    return lhs.specificity < rhs.specificity;
  }
  return lhs.scanOrder < rhs.scanOrder;
}

bool GatherStyleSnapshotInputs(std::span<const svg::SVGElement> roots, IdSet& copiedIds,
                               VectorSet<Entity>& seen, std::vector<svg::SVGElement>& elements,
                               std::string* refusalReason) {
  for (const svg::SVGElement& root : roots) {
    if (!GatherSnapshotElements(root, copiedIds, seen, elements)) {
      SetStyleSnapshotRefusal(refusalReason);
      return false;
    }
  }
  return true;
}

struct SnapshotInputs {
  const IdSet& copiedIds;
  const IdSet& changedAttributes;
  const VectorSet<Entity>& seen;
};

bool MatchNeedsStyleSnapshot(const svg::SVGMatchedStyleSelector& match,
                             const SnapshotInputs& inputs) {
  const bool sheetIsCopied = match.stylesheetElement &&
                             inputs.seen.contains(match.stylesheetElement->entityHandle().entity());
  return !match.isUserAgentStylesheet &&
         SelectorReferencesCopiedId(match.selector,
                                    {inputs.copiedIds, inputs.changedAttributes, sheetIsCopied});
}

bool InsertAffectedProperties(std::span<const RcString> properties, VectorSet<RcString>& affected) {
  bool changed = false;
  for (const RcString& name : properties) {
    changed |= affected.insert(name);
  }
  return changed;
}

VectorSet<RcString> InitiallyAffectedProperties(
    const std::vector<svg::SVGMatchedStyleSelector>& matches, const SnapshotInputs& inputs) {
  VectorSet<RcString> affected;
  for (const auto& match : matches) {
    if (!MatchNeedsStyleSnapshot(match, inputs)) {
      continue;
    }
    for (const auto& declaration : match.declarations) {
      InsertAffectedProperties(declaration.affectedProperties, affected);
    }
  }
  return affected;
}

void ExpandAffectedProperties(const std::vector<svg::SVGMatchedStyleSelector>& matches,
                              VectorSet<RcString>& affected) {
  // A shorthand and its longhands must move together so competing declarations still reconstruct
  // the same cascade after the snapshot becomes inline style.
  bool changed = true;
  while (changed) {
    changed = false;
    for (const auto& match : matches) {
      if (match.isUserAgentStylesheet) {
        continue;
      }
      for (const auto& declaration : match.declarations) {
        if (DeclarationOverlaps(declaration, affected)) {
          changed |= InsertAffectedProperties(declaration.affectedProperties, affected);
        }
      }
    }
  }
}

std::vector<RankedStyleDeclaration> CollectAffectedDeclarations(
    const std::vector<svg::SVGMatchedStyleSelector>& matches, const VectorSet<RcString>& affected) {
  std::vector<RankedStyleDeclaration> declarations;
  std::size_t scanOrder = 0;
  for (const auto& match : matches) {
    if (match.isUserAgentStylesheet) {
      continue;
    }
    for (const auto& candidate : match.declarations) {
      const std::size_t currentOrder = scanOrder++;
      if (!DeclarationOverlaps(candidate, affected)) {
        continue;
      }
      declarations.push_back({
          .specificity = candidate.declaration.important
                             ? css::Specificity::Important(match.specificity)
                             : match.specificity,
          .scanOrder = currentOrder,
          .declaration = &candidate.declaration,
      });
    }
  }
  std::ranges::stable_sort(declarations, RankedStyleDeclarationLess);
  return declarations;
}

// Preserve parsed tokens even when the rule came from an import with no local source range.
// Token::toCssText() alone would concatenate decoded identifier and string contents verbatim.
std::string SerializeSnapshotToken(const css::Token& token) {
  if (const auto* value = token.tryGet<css::Token::String>()) {
    return "\"" + css::SerializeStringContents(value->value, '"') + "\"";
  }
  if (const auto* value = token.tryGet<css::Token::Url>()) {
    return "url(" + css::SerializeUrlTokenValue(value->value) + ")";
  }
  if (const auto* value = token.tryGet<css::Token::Ident>()) {
    return css::SerializeIdentifier(value->value);
  }
  if (const auto* value = token.tryGet<css::Token::Hash>()) {
    // A color such as #123 is an unrestricted hash, not an ID. Escape the body as the
    // continuation of an identifier to preserve an unescaped leading digit in that case.
    if (value->type == css::Token::Hash::Type::Unrestricted) {
      return "#" + css::SerializeIdentifier("_" + value->name.str()).substr(1);
    }
    return "#" + css::SerializeIdentifier(value->name);
  }
  if (const auto* value = token.tryGet<css::Token::AtKeyword>()) {
    return "@" + css::SerializeIdentifier(value->value);
  }
  if (const auto* value = token.tryGet<css::Token::Dimension>()) {
    std::string unit = css::SerializeIdentifier(value->suffixString);
    // A decoded unit beginning with e and a digit must not extend the number's exponent.
    if (unit.starts_with('e') || unit.starts_with('E')) {
      unit.replace(0, 1, unit.front() == 'e' ? "\\65 " : "\\45 ");
    }
    return value->valueString.str() + unit;
  }
  return token.toCssText();
}

void AppendSnapshotComponents(std::string& text, std::span<const css::ComponentValue> values) {
  bool adjacent = false;
  for (const auto& value : values) {
    const bool separate =
        !value.isToken<css::Token::Whitespace>() && !value.isToken<css::Token::Comma>();
    if (adjacent && separate) {
      // A comment prevents merging adjacent tokens without introducing whitespace.
      text += "/**/";
    }
    adjacent = separate;
    if (value.is<css::Token>()) {
      text += SerializeSnapshotToken(value.get<css::Token>());
    } else if (value.is<css::Function>()) {
      const auto& function = value.get<css::Function>();
      text += css::SerializeIdentifier(function.name) + "(";
      AppendSnapshotComponents(text, function.values);
      text += ')';
    } else {
      const auto& block = value.get<css::SimpleBlock>();
      const bool square = block.associatedToken == css::Token::indexOf<css::Token::SquareBracket>();
      const bool curly = block.associatedToken == css::Token::indexOf<css::Token::CurlyBracket>();
      text += square ? '[' : curly ? '{' : '(';
      AppendSnapshotComponents(text, block.values);
      text += square ? ']' : curly ? '}' : ')';
    }
  }
}

std::string SerializeSnapshotDeclaration(const css::Declaration& declaration) {
  std::string text = css::SerializeIdentifier(declaration.name) + ": ";
  AppendSnapshotComponents(text, declaration.values);
  if (declaration.important) {
    text += " !important";
  }
  return text;
}

std::optional<std::string> SerializeStyleSnapshot(
    const std::vector<RankedStyleDeclaration>& declarations, std::size_t& retainedBytes,
    std::string* refusalReason) {
  std::string style;
  for (const RankedStyleDeclaration& ranked : declarations) {
    const std::string text = SerializeSnapshotDeclaration(*ranked.declaration);
    if (text.size() + 2 > kMaximumStyleSnapshotBytes - retainedBytes) {
      SetStyleSnapshotRefusal(refusalReason);
      return std::nullopt;
    }
    style += text;
    style += "; ";
    retainedBytes += text.size() + 2;
  }
  return style;
}

std::optional<std::string> BuildElementStyleSnapshot(const svg::SVGElement& element,
                                                     const SnapshotInputs& inputs,
                                                     svg::SVGStyleQueryBudget& queryBudget,
                                                     std::size_t& retainedBytes,
                                                     std::string* refusalReason) {
  const auto matches = svg::CollectMatchedStyleSelectors(element, &queryBudget);
  if (queryBudget.rejected) {
    SetStyleSnapshotRefusal(refusalReason);
    return std::nullopt;
  }
  VectorSet<RcString> affected = InitiallyAffectedProperties(matches, inputs);
  if (affected.empty()) {
    return std::string();
  }
  ExpandAffectedProperties(matches, affected);
  return SerializeStyleSnapshot(CollectAffectedDeclarations(matches, affected), retainedBytes,
                                refusalReason);
}

std::optional<StyleSnapshotMap> BuildStyleSnapshots(std::span<const svg::SVGElement> roots,
                                                    std::string* refusalReason = nullptr) {
  IdSet copiedIds;
  VectorSet<Entity> seen;
  std::vector<svg::SVGElement> elements;
  if (!GatherStyleSnapshotInputs(roots, copiedIds, seen, elements, refusalReason)) {
    return std::nullopt;
  }
  if (copiedIds.empty()) {
    return StyleSnapshotMap();
  }

  const IdSet changedAttributes = ChangedReferenceAttributes(elements, copiedIds);
  const SnapshotInputs inputs{copiedIds, changedAttributes, seen};
  svg::SVGStyleQueryBudget queryBudget;
  StyleSnapshotMap snapshots;
  std::size_t retainedBytes = 0;
  for (const svg::SVGElement& element : elements) {
    std::optional<std::string> style =
        BuildElementStyleSnapshot(element, inputs, queryBudget, retainedBytes, refusalReason);
    if (!style.has_value()) {
      return std::nullopt;
    }
    if (!style->empty()) {
      snapshots.insert_or_assign(element.entityHandle().entity(), std::move(*style));
    }
  }
  return snapshots;
}

/// Recursively collect every `id` attribute in the subtree rooted at \p element.
void collectIds(const svg::SVGElement& element, IdSet& out) {
  const RcString id = element.id();
  if (!id.empty()) {
    out.insert(id.str());
  }
  for (auto child = element.firstChild(); child; child = child->nextSibling()) {
    collectIds(*child, out);
  }
}

struct TokenSpan {
  css::Token token;
  std::size_t start = 0;
  std::size_t end = 0;
  std::pair<std::size_t, std::size_t> urlRange = {0, 0};
};

std::vector<TokenSpan> tokenizeCss(std::string_view cssText) {
  std::vector<TokenSpan> tokens;
  css::parser::details::Tokenizer tokenizer(cssText);
  while (!tokenizer.isEOF()) {
    css::Token token = tokenizer.next();
    if (token.is<css::Token::EofToken>()) {
      break;
    }
    const std::size_t start = token.offset().offset.value_or(0);
    const std::size_t end = tokenizer.endOffset();
    const std::pair<std::size_t, std::size_t> urlRange =
        token.is<css::Token::Url>() ? tokenizer.urlValueRange() : std::make_pair(start, end);
    tokens.push_back(TokenSpan{
        .token = std::move(token),
        .start = start,
        .end = end,
        .urlRange = urlRange,
    });
  }
  return tokens;
}

bool isUrlFunction(const css::Token& token) {
  return token.is<css::Token::Function>() &&
         StringUtils::EqualsLowercase(token.get<css::Token::Function>().name,
                                      std::string_view("url"));
}

/// Find the index of the quoted string argument of a `url("...")` function call at \p fnIndex.
std::optional<std::size_t> findUrlFunctionStringArg(const std::vector<TokenSpan>& tokens,
                                                    std::size_t fnIndex) {
  std::size_t j = fnIndex + 1;
  while (j < tokens.size() && tokens[j].token.is<css::Token::Whitespace>()) {
    ++j;
  }
  if (j < tokens.size() && tokens[j].token.is<css::Token::String>()) {
    return j;
  }
  return std::nullopt;
}

/// The id that \p url names in its own document, or an empty string if it names none.
std::string SameDocumentId(std::string_view url) {
  if (url.size() > svg::Reference::kMaximumHrefBytes) {
    return std::string();
  }
  return svg::Reference{RcString(url)}.sameDocumentId().str();
}

/// Add the id that \p url names in its own document to \p out, if it names one.
void InsertSameDocumentId(std::string_view url, VectorSet<std::string>& out) {
  if (std::string id = SameDocumentId(url); !id.empty()) {
    out.insert(std::move(id));
  }
}

/// Collect every internal `#id` referenced by `url(#id)`, `url("#id")`, or `url('#id')`
/// in \p cssText using the CSS tokenizer (which ignores CSS comments).
void scanCssUrlReferences(std::string_view cssText, VectorSet<std::string>& out) {
  const std::vector<TokenSpan> tokens = tokenizeCss(cssText);
  for (std::size_t i = 0; i < tokens.size(); ++i) {
    if (tokens[i].token.is<css::Token::Url>()) {
      InsertSameDocumentId(tokens[i].token.get<css::Token::Url>().value, out);
    } else if (isUrlFunction(tokens[i].token)) {
      if (const std::optional<std::size_t> argIdx = findUrlFunctionStringArg(tokens, i)) {
        InsertSameDocumentId(tokens[*argIdx].token.get<css::Token::String>().value, out);
      }
    }
  }
}

/// Whether `tokens[hashIndex]` is a selector `#id` rather than a hex color in a declaration value.
bool isSelectorHashToken(const std::vector<TokenSpan>& tokens, std::size_t hashIndex) {
  std::optional<std::size_t> colonIndex;
  for (std::size_t i = hashIndex; i > 0; --i) {
    const css::Token& prev = tokens[i - 1].token;
    if (prev.is<css::Token::CurlyBracket>() || prev.is<css::Token::CloseCurlyBracket>() ||
        prev.is<css::Token::Semicolon>()) {
      return true;
    }
    if (prev.is<css::Token::Colon>()) {
      colonIndex = i - 1;
      break;
    }
  }
  if (!colonIndex.has_value()) {
    return true;
  }
  for (std::size_t i = *colonIndex + 1; i < tokens.size(); ++i) {
    const css::Token& tok = tokens[i].token;
    if (tok.is<css::Token::CurlyBracket>()) {
      return true;
    }
    if (tok.is<css::Token::Semicolon>() || tok.is<css::Token::CloseCurlyBracket>()) {
      return false;
    }
  }
  return false;
}

struct CssTextReplacement {
  std::size_t start = 0;
  std::size_t end = 0;
  std::string bytes;
};

std::optional<CssTextReplacement> makeUrlTokenReplacement(
    const TokenSpan& span, const VectorMap<std::string, std::string>& renames) {
  const auto it = renames.find(SameDocumentId(span.token.get<css::Token::Url>().value));
  if (it == renames.end()) {
    return std::nullopt;
  }
  return CssTextReplacement{
      .start = span.urlRange.first,
      .end = span.urlRange.second,
      .bytes = css::SerializeUrlTokenValue(svg::Reference::UrlForId(it->second)),
  };
}

std::optional<CssTextReplacement> makeUrlFunctionReplacement(
    std::string_view cssText, const std::vector<TokenSpan>& tokens, std::size_t fnIndex,
    const VectorMap<std::string, std::string>& renames) {
  const std::optional<std::size_t> argIdx = findUrlFunctionStringArg(tokens, fnIndex);
  if (!argIdx.has_value()) {
    return std::nullopt;
  }
  const auto it =
      renames.find(SameDocumentId(tokens[*argIdx].token.get<css::Token::String>().value));
  if (it == renames.end()) {
    return std::nullopt;
  }
  const TokenSpan& strTok = tokens[*argIdx];
  const char quote = (strTok.start < cssText.size() &&
                      (cssText[strTok.start] == '"' || cssText[strTok.start] == '\''))
                         ? cssText[strTok.start]
                         : '"';
  return CssTextReplacement{
      .start = strTok.start,
      .end = strTok.end,
      .bytes = std::string(1, quote) +
               css::SerializeStringContents(svg::Reference::UrlForId(it->second), quote) + quote,
  };
}

std::optional<CssTextReplacement> makeHashSelectorReplacement(
    const std::vector<TokenSpan>& tokens, std::size_t hashIndex,
    const VectorMap<std::string, std::string>& renames) {
  const auto& hash = tokens[hashIndex].token.get<css::Token::Hash>();
  auto it = renames.find(std::string_view(hash.name));
  if (it == renames.end() || !isSelectorHashToken(tokens, hashIndex)) {
    return std::nullopt;
  }
  return CssTextReplacement{
      .start = tokens[hashIndex].start,
      .end = tokens[hashIndex].end,
      .bytes = "#" + css::SerializeIdentifier(it->second),
  };
}

std::string applyCssTextReplacements(std::string_view cssText,
                                     const std::vector<CssTextReplacement>& replacements) {
  if (replacements.empty()) {
    return std::string(cssText);
  }
  std::string out;
  out.reserve(cssText.size());
  std::size_t cursor = 0;
  for (const CssTextReplacement& rep : replacements) {
    if (rep.start < cursor || rep.end > cssText.size()) {
      continue;
    }
    out.append(cssText.substr(cursor, rep.start - cursor));
    out.append(rep.bytes);
    cursor = rep.end;
  }
  out.append(cssText.substr(cursor));
  return out;
}

/// Rewrite CSS `url(#oldId)`, `url("#oldId")`, `url('#oldId')`, and (for `<style>` text)
/// selector `#oldId` tokens according to \p renames.
std::string rewriteCssReferences(std::string_view cssText,
                                 const VectorMap<std::string, std::string>& renames,
                                 bool rewriteHashSelectors) {
  if (renames.empty()) {
    return std::string(cssText);
  }
  const std::vector<TokenSpan> tokens = tokenizeCss(cssText);
  std::vector<CssTextReplacement> replacements;

  for (std::size_t i = 0; i < tokens.size(); ++i) {
    std::optional<CssTextReplacement> replacement;
    if (tokens[i].token.is<css::Token::Url>()) {
      replacement = makeUrlTokenReplacement(tokens[i], renames);
    } else if (isUrlFunction(tokens[i].token)) {
      replacement = makeUrlFunctionReplacement(cssText, tokens, i, renames);
    } else if (rewriteHashSelectors && tokens[i].token.is<css::Token::Hash>()) {
      replacement = makeHashSelectorReplacement(tokens, i, renames);
    }
    if (replacement.has_value()) {
      replacements.push_back(std::move(*replacement));
    }
  }

  return applyCssTextReplacements(cssText, replacements);
}

bool isAnimationElement(const xml::XMLNode& node) {
  const xml::XMLQualifiedNameRef tag = node.tagName();
  const bool animation = tag.name == "animate" || tag.name == "animateMotion" ||
                         tag.name == "animateTransform" || tag.name == "set";
  if (!animation) {
    return false;
  }
  return node.getNamespaceUri(tag.namespacePrefix) == "http://www.w3.org/2000/svg";
}

bool isAnimationTimingAttribute(const xml::XMLQualifiedNameRef& attrName) {
  return attrName.namespacePrefix.empty() && (attrName.name == "begin" || attrName.name == "end");
}

std::string rewriteAnimationTimingReferences(std::string_view value,
                                             const VectorMap<std::string, std::string>& renames) {
  const std::vector<svg::SVGAnimationTimingReference> references =
      svg::AnimationTimingSourceReferences(value);
  std::vector<CssTextReplacement> replacements;
  replacements.reserve(references.size());
  for (const svg::SVGAnimationTimingReference& reference : references) {
    const auto rename = renames.find(reference.sourceId);
    const std::optional<std::size_t>& start = reference.sourceIdRange.start.offset;
    const std::optional<std::size_t>& end = reference.sourceIdRange.end.offset;
    if (rename == renames.end() || !start.has_value() || !end.has_value() || *end < *start ||
        *end > value.size()) {
      continue;
    }
    replacements.push_back({.start = *start, .end = *end, .bytes = rename->second});
  }
  return applyCssTextReplacements(value, replacements);
}

std::string rewriteAnimatedHrefReferences(const xml::XMLQualifiedNameRef& attrName,
                                          std::string_view value,
                                          const VectorMap<std::string, std::string>& renames) {
  std::vector<CssTextReplacement> replacements;
  VisitAnimatedHrefReferences(attrName, value, [&](const AnimatedHrefReference& reference) {
    if (const auto rename = renames.find(reference.id); rename != renames.end()) {
      replacements.push_back({.start = reference.start,
                              .end = reference.end,
                              .bytes = AnimatedHrefForId(attrName, rename->second)});
    }
    return true;
  });
  return applyCssTextReplacements(value, replacements);
}

bool isHrefAttribute(const xml::XMLQualifiedNameRef& attrName) {
  return attrName.name == "href" &&
         (attrName.namespacePrefix.empty() || attrName.namespacePrefix == "xlink");
}

bool isStyleElement(const xml::XMLNode& node) {
  return node.type() == xml::XMLNode::Type::Element && node.tagName().name == "style";
}

bool isTextOrCDataNode(const xml::XMLNode& node) {
  return node.type() == xml::XMLNode::Type::Data || node.type() == xml::XMLNode::Type::CData;
}

void collectAttributeReferences(const xml::XMLNode& node, const xml::XMLQualifiedNameRef& attrName,
                                std::string_view value, VectorSet<std::string>& referencedIds) {
  if (isHrefAttribute(attrName)) {
    InsertSameDocumentId(value, referencedIds);
  } else if (isAnimationTimingAttribute(attrName) && isAnimationElement(node)) {
    for (const std::string& id : svg::AnimationTimingSourceIds(value)) {
      referencedIds.insert(id);
    }
  } else if (IsAnimatedHrefAttribute(node, attrName)) {
    VisitAnimatedHrefReferences(attrName, value, [&](const AnimatedHrefReference& reference) {
      referencedIds.insert(std::string(reference.id));
      return true;
    });
  } else {
    scanCssUrlReferences(value, referencedIds);
  }
}

IdSet ChangedReferenceAttributes(std::span<const svg::SVGElement> elements, const IdSet& ids) {
  IdSet result;
  for (const auto& element : elements) {
    const auto node = xml::XMLNode::TryCast(element.entityHandle());
    if (!node) {
      continue;
    }
    for (const auto& name : node->attributes()) {
      const auto value = node->getAttribute(name);
      if (!value || name.name == "id" || result.contains(std::string(name.name))) {
        continue;
      }
      VectorSet<std::string> references;
      collectAttributeReferences(*node, name, *value, references);
      if (std::ranges::any_of(references, [&](const auto& id) { return ids.contains(id); })) {
        result.insert(std::string(name.name));
      }
    }
  }
  return result;
}

void collectElementAttributeIdsAndRefs(const xml::XMLNode& node,
                                       std::vector<std::string>& definedIds,
                                       VectorSet<std::string>& referencedIds) {
  for (const xml::XMLQualifiedNameRef& attrName : node.attributes()) {
    const std::optional<RcString> value = node.getAttribute(attrName);
    if (!value.has_value()) {
      continue;
    }
    const std::string_view sv(*value);
    if (attrName.namespacePrefix.empty() && attrName.name == "id") {
      if (!sv.empty()) {
        definedIds.emplace_back(sv);
      }
    } else if (!IsAnimatedHrefAttribute(node, attrName)) {
      // An animation may name a missing element; its other values still apply.
      collectAttributeReferences(node, attrName, sv, referencedIds);
    }
  }
}

/// Walk the parsed fragment XML subtree to collect defined element `id`s and referenced `#id`s.
void collectFragmentIdsAndRefs(const xml::XMLNode& node, std::vector<std::string>& definedIds,
                               VectorSet<std::string>& referencedIds) {
  if (node.type() != xml::XMLNode::Type::Element) {
    return;
  }
  collectElementAttributeIdsAndRefs(node, definedIds, referencedIds);

  const bool inStyle = isStyleElement(node);
  for (auto child = node.firstChild(); child.has_value(); child = child->nextSibling()) {
    if (inStyle && isTextOrCDataNode(*child)) {
      if (const std::optional<RcString> text = child->value()) {
        scanCssUrlReferences(*text, referencedIds);
      }
    } else if (child->type() == xml::XMLNode::Type::Element) {
      collectFragmentIdsAndRefs(*child, definedIds, referencedIds);
    }
  }
}

/// Add the ids that animations of `href` in the subtree of \p node name to \p ids.
void collectAnimatedHrefIds(const xml::XMLNode& node, std::unordered_set<std::string>& ids) {
  if (node.type() != xml::XMLNode::Type::Element) {
    return;
  }
  for (const xml::XMLQualifiedNameRef& attrName : node.attributes()) {
    const std::optional<RcString> value = node.getAttribute(attrName);
    if (value.has_value() && IsAnimatedHrefAttribute(node, attrName)) {
      VisitAnimatedHrefTargets(attrName, *value, [&ids](const AnimatedHrefReference& reference) {
        ids.insert(std::string(reference.id));
        return true;
      });
    }
  }
  for (auto child = node.firstChild(); child.has_value(); child = child->nextSibling()) {
    collectAnimatedHrefIds(*child, ids);
  }
}

void copySingleAttributeWithRenames(xml::XMLNode& cloned, const xml::XMLQualifiedNameRef& attrName,
                                    std::string_view sv,
                                    const VectorMap<std::string, std::string>& renames) {
  if (renames.empty()) {
    cloned.setAttribute(attrName, sv);
    return;
  }
  if (attrName.namespacePrefix.empty() && attrName.name == "id") {
    auto it = renames.find(sv);
    cloned.setAttribute(attrName, it != renames.end() ? std::string_view(it->second) : sv);
    return;
  }
  if (isHrefAttribute(attrName)) {
    const auto it = renames.find(SameDocumentId(sv));
    if (it != renames.end()) {
      cloned.setAttribute(attrName, svg::Reference::UrlForId(it->second));
    } else {
      cloned.setAttribute(attrName, sv);
    }
    return;
  }
  cloned.setAttribute(attrName, rewriteCssReferences(sv, renames, /*rewriteHashSelectors=*/false));
}

void copyElementAttributesWithRenames(const xml::XMLNode& srcNode, xml::XMLNode& cloned,
                                      const VectorMap<std::string, std::string>& renames) {
  for (const xml::XMLQualifiedNameRef& attrName : srcNode.attributes()) {
    if (const std::optional<RcString> value = srcNode.getAttribute(attrName)) {
      if (isAnimationTimingAttribute(attrName) && isAnimationElement(srcNode)) {
        cloned.setAttribute(attrName, rewriteAnimationTimingReferences(*value, renames));
      } else if (IsAnimatedHrefAttribute(srcNode, attrName)) {
        cloned.setAttribute(attrName, rewriteAnimatedHrefReferences(attrName, *value, renames));
      } else {
        copySingleAttributeWithRenames(cloned, attrName, *value, renames);
      }
    }
  }
}

xml::XMLNode cloneStyleTextNode(xml::XMLDocument& destXml, const xml::XMLNode& srcChild,
                                const VectorMap<std::string, std::string>& renames) {
  const RcString text = srcChild.value().value_or(RcString());
  const std::string rewritten = rewriteCssReferences(text, renames, /*rewriteHashSelectors=*/true);
  return srcChild.type() == xml::XMLNode::Type::CData
             ? xml::XMLNode::CreateCDataNode(destXml, std::string_view(rewritten))
             : xml::XMLNode::CreateDataNode(destXml, std::string_view(rewritten));
}

std::optional<xml::XMLNode> cloneXmlNodeWithRenames(
    xml::XMLDocument& destXml, const xml::XMLNode& srcNode,
    const VectorMap<std::string, std::string>& renames,
    const StyleSnapshotMap* styleSnapshots = nullptr);

/// Copy \p srcNode's attributes and children onto the empty element \p cloned, applying
/// \p renames as \ref cloneXmlNodeWithRenames does.
void copyElementContentsWithRenames(xml::XMLDocument& destXml, const xml::XMLNode& srcNode,
                                    xml::XMLNode& cloned,
                                    const VectorMap<std::string, std::string>& renames,
                                    const StyleSnapshotMap* styleSnapshots = nullptr) {
  copyElementAttributesWithRenames(srcNode, cloned, renames);
  if (styleSnapshots) {
    const auto snapshot = styleSnapshots->find(srcNode.entityHandle().entity());
    if (snapshot != styleSnapshots->end()) {
      std::string style =
          rewriteCssReferences(snapshot->second, renames, /*rewriteHashSelectors=*/false);
      if (const auto existing = cloned.getAttribute("style"); existing && !existing->empty()) {
        style += *existing;
      }
      cloned.setAttribute("style", style);
    }
  }

  const bool inStyle = isStyleElement(srcNode);
  for (auto child = srcNode.firstChild(); child.has_value(); child = child->nextSibling()) {
    if (inStyle && isTextOrCDataNode(*child)) {
      cloned.appendChild(cloneStyleTextNode(destXml, *child, renames));
    } else if (auto clonedChild =
                   cloneXmlNodeWithRenames(destXml, *child, renames, styleSnapshots)) {
      cloned.appendChild(*clonedChild);
    }
  }
}

xml::XMLNode cloneElementWithRenames(xml::XMLDocument& destXml, const xml::XMLNode& srcNode,
                                     const VectorMap<std::string, std::string>& renames,
                                     const StyleSnapshotMap* styleSnapshots = nullptr) {
  xml::XMLNode cloned = xml::XMLNode::CreateElementNode(destXml, srcNode.tagName());
  copyElementContentsWithRenames(destXml, srcNode, cloned, renames, styleSnapshots);
  return cloned;
}

/// Recursively clone \p srcNode from the scratch fragment document into \p destXml while applying
/// \p renames to element ids and their parsed href, animation-timing, and CSS references.
std::optional<xml::XMLNode> cloneXmlNodeWithRenames(
    xml::XMLDocument& destXml, const xml::XMLNode& srcNode,
    const VectorMap<std::string, std::string>& renames, const StyleSnapshotMap* styleSnapshots) {
  switch (srcNode.type()) {
    case xml::XMLNode::Type::Element:
      return cloneElementWithRenames(destXml, srcNode, renames, styleSnapshots);
    case xml::XMLNode::Type::Data:
      return xml::XMLNode::CreateDataNode(destXml, srcNode.value().value_or(RcString()));
    case xml::XMLNode::Type::CData:
      return xml::XMLNode::CreateCDataNode(destXml, srcNode.value().value_or(RcString()));
    case xml::XMLNode::Type::Comment:
      return xml::XMLNode::CreateCommentNode(destXml, srcNode.value().value_or(RcString()));
    case xml::XMLNode::Type::ProcessingInstruction:
      return xml::XMLNode::CreateProcessingInstructionNode(destXml, srcNode.tagName().name,
                                                           srcNode.value().value_or(RcString()));
    case xml::XMLNode::Type::Document:
    case xml::XMLNode::Type::DocType:
    case xml::XMLNode::Type::XMLDeclaration: return std::nullopt;
  }
  return std::nullopt;
}

/// Suffix appended to colliding ids by Paste.
constexpr std::string_view kPastedIdSuffix = "_pasted";

/// Suffix appended to colliding ids by Duplicate.
constexpr std::string_view kDuplicatedIdSuffix = "_copy";

/// Generate a unique id from \p base by appending \p suffix, then \p suffix followed by 2, 3,
/// ... until it does not appear in \p taken and \p reserved does not name it. The chosen id is
/// inserted into \p taken.
///
/// The candidates are distinct and differ in more than case, so each taken or reserved id names at
/// most one and one of the first `taken.size() + reserved ids + 1` is free; every lookup is a hash
/// lookup, so the work is linear in the document's ids even when it already defines
/// `base_pasted`, `base_pasted2`, ... `base_pastedN`.
std::string makePastedId(const std::string& base, IdSet& taken,
                         std::string_view suffix = kPastedIdSuffix,
                         const ReferencedIds* reserved = nullptr) {
  const std::string root = (base.empty() ? std::string("shape") : base) + std::string(suffix);
  const std::size_t maxAttempts =
      taken.size() +
      (reserved != nullptr ? reserved->ids.size() + reserved->caseInsensitiveIds.size() : 0u);
  for (std::size_t attempt = 0; attempt <= maxAttempts; ++attempt) {
    std::string candidate = attempt == 0 ? root : root + std::to_string(attempt + 1u);
    if (!taken.contains(candidate) && (reserved == nullptr || !reserved->names(candidate))) {
      taken.insert(candidate);
      return candidate;
    }
  }
  UTILS_RELEASE_ASSERT_MSG(false, "more distinct candidates than taken ids");
  return root;  // Unreachable; the assert may compile out, and the function must return a value.
}

/// Resolve the paste container element DOM-first. Falls back to the root `<svg>` if
/// \p selectedGroup is unset, not a `<g>`/`<svg>`, or does not belong to \p document.
svg::SVGElement resolvePasteParent(const svg::SVGDocument& document, PastePlacement placement,
                                   const std::optional<svg::SVGElement>& selectedGroup) {
  const svg::SVGElement root = document.svgElement();
  if (placement != PastePlacement::EndOfRootOffset || !selectedGroup.has_value()) {
    return root;
  }
  if (!selectedGroup->belongsToRegistry(&document.unsafeRegistry())) {
    return root;
  }
  const std::optional<xml::XMLQualifiedName> tag = selectedGroup->tryTagName();
  if (!tag.has_value() || (tag->name != "g" && tag->name != "svg")) {
    return root;
  }
  for (std::optional<svg::SVGElement> current = *selectedGroup; current.has_value();
       current = current->parentElement()) {
    if (*current == root) {
      return *selectedGroup;
    }
  }
  return root;
}

/// Find the first element with `id == targetId` inside the subtree rooted at \p root.
std::optional<svg::SVGElement> findElementByIdInSubtree(const svg::SVGElement& root,
                                                        std::string_view targetId) {
  if (root.id() == targetId) {
    return root;
  }
  for (auto child = root.firstChild(); child.has_value(); child = child->nextSibling()) {
    if (auto found = findElementByIdInSubtree(*child, targetId)) {
      return found;
    }
  }
  return std::nullopt;
}

/// Combined world-space bounds of any geometry elements in \p selection.
std::optional<Box2d> combinedSelectionBounds(const std::vector<svg::SVGElement>& selection) {
  std::optional<Box2d> combined;
  for (const auto& element : selection) {
    auto geometry = element;
    auto geo = geometry.tryCast<svg::SVGGeometryElement>();
    if (!geo.has_value()) {
      continue;
    }
    auto bounds = geo->worldBounds();
    if (!bounds.has_value()) {
      continue;
    }
    if (!combined.has_value()) {
      combined = *bounds;
    } else {
      combined->addPoint(bounds->topLeft);
      combined->addPoint(bounds->bottomRight);
    }
  }
  return combined;
}

struct ParsedClipboardFragment {
  xml::XMLDocument document;
  xml::XMLNode rootNode;
};

std::optional<ParsedClipboardFragment> parseClipboardFragment(std::string_view svgFragment) {
  std::string wrapped =
      "<svg xmlns=\"http://www.w3.org/2000/svg\" "
      "xmlns:xlink=\"http://www.w3.org/1999/xlink\">";
  wrapped += svgFragment;
  wrapped += "</svg>";

  const svg::parser::SVGParser::Options editorOptions = EditorParseOptions();
  xml::XMLParser::Options xmlOptions = xml::XMLParser::Options::ParseAll();
  xmlOptions.maximumInputSize = editorOptions.maximumInputSize;
  xmlOptions.maxElements = editorOptions.maximumTreeNodes;
  xmlOptions.maxNestingDepth = static_cast<int>(std::min(
      editorOptions.maximumTreeDepth, static_cast<std::size_t>(std::numeric_limits<int>::max())));

  auto parsed = xml::XMLParser::Parse(wrapped, xmlOptions);
  if (parsed.hasError()) {
    return std::nullopt;
  }
  xml::XMLDocument fragmentDoc = std::move(parsed).result();
  const std::optional<xml::XMLNode> fragmentRootNode = fragmentDoc.root().firstChild();
  if (!fragmentRootNode.has_value() || fragmentRootNode->type() != xml::XMLNode::Type::Element ||
      fragmentRootNode->nextSibling().has_value()) {
    return std::nullopt;
  }
  return ParsedClipboardFragment{
      .document = std::move(fragmentDoc),
      .rootNode = *fragmentRootNode,
  };
}

std::optional<std::string> findMissingReference(const VectorSet<std::string>& referencedIds,
                                                const IdSet& fragmentIdSet,
                                                const IdSet& existingIds) {
  for (const auto& ref : referencedIds) {
    if (!fragmentIdSet.contains(ref) && !existingIds.contains(ref)) {
      return ref;
    }
  }
  return std::nullopt;
}

VectorMap<std::string, std::string> buildPasteIdRenames(const std::vector<std::string>& fragmentIds,
                                                        const IdSet& existingIds, IdSet& taken,
                                                        std::string_view suffix = kPastedIdSuffix,
                                                        const ReferencedIds* reserved = nullptr) {
  for (const std::string& id : fragmentIds) {
    taken.insert(id);
  }
  VectorMap<std::string, std::string> renames;
  for (const std::string& id : fragmentIds) {
    if (existingIds.contains(id) && !renames.contains(id)) {
      renames[id] = makePastedId(id, taken, suffix, reserved);
    }
  }
  return renames;
}

std::vector<std::string> resolvePastedElementIds(const std::vector<std::string>& sourceElementIds,
                                                 const VectorMap<std::string, std::string>& renames,
                                                 const std::string& wrapperId) {
  std::vector<std::string> pastedIds;
  for (const std::string& id : sourceElementIds) {
    if (id.empty()) {
      continue;
    }
    auto it = renames.find(id);
    pastedIds.push_back(it != renames.end() ? it->second : id);
  }
  if (pastedIds.empty()) {
    pastedIds.push_back(wrapperId);
  }
  return pastedIds;
}

svg::SVGGElement buildPasteWrapperElement(svg::SVGDocument& document,
                                          const xml::XMLNode& fragmentRootNode,
                                          PastePlacement placement, const std::string& wrapperId,
                                          const VectorMap<std::string, std::string>& renames) {
  svg::SVGGElement wrapper = svg::SVGGElement::Create(document);
  xml::XMLDocument destXml = document.xmlDocument();
  xml::XMLNode wrapperNode = xml::XMLNode::CreateElementNodeOn(destXml, wrapper.entityHandle(),
                                                               xml::XMLQualifiedNameRef("g"));
  wrapperNode.setAttribute("id", wrapperId);
  if (placement == PastePlacement::EndOfRootOffset) {
    wrapperNode.setAttribute("transform", "translate(20,20)");
  }
  for (auto child = fragmentRootNode.firstChild(); child.has_value();
       child = child->nextSibling()) {
    if (auto cloned = cloneXmlNodeWithRenames(destXml, *child, renames)) {
      wrapperNode.appendChild(*cloned);
    }
  }
  return wrapper;
}

std::vector<svg::SVGElement> collectPastedElements(
    const svg::SVGGElement& wrapper, const std::vector<std::string>& pastedElementIds) {
  std::vector<svg::SVGElement> elements;
  for (const std::string& id : pastedElementIds) {
    if (auto found = findElementByIdInSubtree(wrapper, id)) {
      elements.push_back(*found);
    }
  }
  if (elements.empty()) {
    elements.push_back(wrapper);
  }
  return elements;
}

bool SelectorEndsWithPseudoElement(const css::ComplexSelector& selector) {
  return !selector.entries.empty() &&
         std::ranges::any_of(selector.entries.back().compoundSelector.entries,
                             [](const auto& part) {
                               return std::holds_alternative<css::PseudoElementSelector>(part);
                             });
}

bool SubtreeHasShadowTreeHost(xml::XMLNode node) {
  const std::string_view tag = node.tagName().name;
  if (tag == "use" || tag == "pattern" || tag == "mask" || tag == "marker") {
    return true;
  }
  for (auto child = node.firstChild(); child; child = child->nextSibling()) {
    if (child->type() == xml::XMLNode::Type::Element && SubtreeHasShadowTreeHost(*child)) {
      return true;
    }
  }
  return false;
}

bool SubtreeHasStyleElement(xml::XMLNode node) {
  if (isStyleElement(node)) {
    return true;
  }
  for (auto child = node.firstChild(); child; child = child->nextSibling()) {
    if (child->type() == xml::XMLNode::Type::Element && SubtreeHasStyleElement(*child)) {
      return true;
    }
  }
  return false;
}

void AppendScopedSelectorReplacements(std::string_view text, const SourceRange& range,
                                      const css::ComplexSelector& selector, std::string_view scope,
                                      std::string_view scopeMarker, std::string_view rootMarker,
                                      std::vector<CssTextReplacement>& replacements) {
  if (!range.start.offset || !range.end.offset || *range.end.offset > text.size()) {
    return;
  }
  const std::size_t start = *range.start.offset;
  const std::size_t end = *range.end.offset;
  const std::vector<TokenSpan> tokens = tokenizeCss(text.substr(start, end - start));
  const auto last = std::find_if(tokens.rbegin(), tokens.rend(), [](const TokenSpan& token) {
    return !token.token.is<css::Token::Whitespace>();
  });
  if (scopeMarker.empty() || SelectorEndsWithPseudoElement(selector) || last == tokens.rend()) {
    replacements.push_back(
        {.start = start, .end = start, .bytes = std::string("#") + std::string(scope) + " "});
  } else {
    // INVARIANT: Scope subjects by a zero-specificity attribute marker rather than an ancestor
    // `#scope` combinator so rules still match cloned `<use>` shadow trees without crossing the
    // shadow boundary (SVG 2 section 5.5.3).
    const std::size_t subjectEnd = start + last->end;
    replacements.push_back({.start = subjectEnd,
                            .end = subjectEnd,
                            .bytes = std::format(":where([{}=\"{}\"])", scopeMarker, scope)});
  }
  for (std::size_t i = 0; i + 1 < tokens.size(); ++i) {
    if (tokens[i].token.is<css::Token::Colon>() && tokens[i + 1].token.is<css::Token::Ident>() &&
        StringUtils::EqualsLowercase(tokens[i + 1].token.get<css::Token::Ident>().value,
                                     std::string_view("root"))) {
      replacements.push_back({.start = start + tokens[i].start,
                              .end = start + tokens[i + 1].end,
                              .bytes = std::format("[{}]", rootMarker)});
    }
  }
}

void RewriteRecordingSelectors(xml::XMLNode node, auto appendReplacements) {
  if (isStyleElement(node)) {
    std::vector<xml::XMLNode> contentNodes;
    std::string text;
    for (auto child = node.firstChild(); child; child = child->nextSibling()) {
      if (isTextOrCDataNode(*child)) {
        contentNodes.push_back(*child);
        text += child->value().value_or(RcString()).str();
      }
    }
    if (!contentNodes.empty()) {
      ParseWarningSink warnings = ParseWarningSink::Disabled();
      const auto sheet = css::parser::StylesheetParser::Parse(
          text, warnings, {.supportsDeclaration = &svg::PropertyRegistry::supportsDeclaration});
      std::vector<CssTextReplacement> replacements;
      for (const auto& rule : sheet.rulesInAnyMedia()) {
        for (std::size_t i = 0; i < rule.selectorEntrySourceRanges.size(); ++i) {
          appendReplacements(text, rule.selectorEntrySourceRanges[i], rule.selector.entries[i],
                             replacements);
        }
      }
      std::ranges::sort(replacements, [](const auto& a, const auto& b) {
        return std::tie(a.start, a.end) < std::tie(b.start, b.end);
      });
      text = applyCssTextReplacements(text, replacements);
      contentNodes.front().setValue(std::string_view(text));
      for (auto extra : std::span(contentNodes).subspan(1)) {
        extra.remove();
      }
    }
  }
}
void ScopeRecordingStyle(xml::XMLNode node, std::string_view scope, std::string_view scopeMarker,
                         std::string_view rootMarker) {
  if (!scopeMarker.empty() && !isStyleElement(node)) {
    node.setAttribute(std::string_view(scopeMarker), scope);
  }
  RewriteRecordingSelectors(node, [&](std::string_view text, const SourceRange& range,
                                      const css::ComplexSelector& selector,
                                      std::vector<CssTextReplacement>& replacements) {
    AppendScopedSelectorReplacements(text, range, selector, scope, scopeMarker, rootMarker,
                                     replacements);
  });
  for (auto child = node.firstChild(); child;) {
    auto next = child->nextSibling();
    if (child->type() == xml::XMLNode::Type::Element) {
      const auto tag = child->tagName();
      if (tag.name == "script" || tag.name == "foreignObject") {
        child->remove();
      } else {
        ScopeRecordingStyle(*child, scope, scopeMarker, rootMarker);
      }
    }
    child = next;
  }
  for (const auto& attr : node.attributes()) {
    if (std::string_view(attr.name).starts_with("on") ||
        (node.tagName().name == "a" && isHrefAttribute(attr))) {
      node.removeAttribute(attr);
    }
  }
}

bool SubtreeHasAttributeLocalName(xml::XMLNode node, std::string_view name) {
  for (const auto& attribute : node.attributes()) {
    if (attribute.name == name) {
      return true;
    }
  }
  for (auto child = node.firstChild(); child; child = child->nextSibling()) {
    if (child->type() == xml::XMLNode::Type::Element &&
        SubtreeHasAttributeLocalName(*child, name)) {
      return true;
    }
  }
  return false;
}

std::string UniqueRecordingMarker(xml::XMLNode root, std::string_view base) {
  std::string marker(base);
  for (std::size_t suffix = 2; SubtreeHasAttributeLocalName(root, marker); ++suffix) {
    marker = std::format("{}-{}", base, suffix);
  }
  return marker;
}

struct RecordingSelectorMirrors {
  std::map<std::string, std::string> byLocalName;
};

void AddRecordingSelectorMirrors(const xml::XMLNode& source, xml::XMLNode copy,
                                 const RecordingSelectorMirrors& mirrors) {
  for (const auto& name : source.attributes()) {
    const auto mirror = mirrors.byLocalName.find(name.name.str());
    if (mirror != mirrors.byLocalName.end()) {
      copy.setAttribute(xml::XMLQualifiedName(name.namespacePrefix, RcString(mirror->second)),
                        *source.getAttribute(name));
    }
  }
  auto sourceChild = source.firstChild();
  auto copyChild = copy.firstChild();
  while (sourceChild && copyChild) {
    if (sourceChild->type() == xml::XMLNode::Type::Element &&
        copyChild->type() == xml::XMLNode::Type::Element) {
      AddRecordingSelectorMirrors(*sourceChild, *copyChild, mirrors);
    }
    sourceChild = sourceChild->nextSibling();
    copyChild = copyChild->nextSibling();
  }
}

struct SelectorAttributeTokenRange {
  std::size_t first;
  std::size_t end;
  std::string_view localName;
};

const css::Token::Ident* SelectorIdentAt(std::span<const TokenSpan> tokens, std::size_t index) {
  return index < tokens.size() ? tokens[index].token.tryGet<css::Token::Ident>() : nullptr;
}

bool SelectorDelimAt(std::span<const TokenSpan> tokens, std::size_t index, char value) {
  const auto* delim =
      index < tokens.size() ? tokens[index].token.tryGet<css::Token::Delim>() : nullptr;
  return delim && delim->value == value;
}

std::optional<SelectorAttributeTokenRange> FindSelectorAttributeTokenRange(
    std::span<const TokenSpan> tokens, std::size_t openIndex) {
  std::size_t first = openIndex + 1u;
  while (first < tokens.size() && tokens[first].token.is<css::Token::Whitespace>()) {
    ++first;
  }
  const auto* firstIdent = SelectorIdentAt(tokens, first);
  const bool emptyPrefix = SelectorDelimAt(tokens, first, '|');
  if (!firstIdent && !SelectorDelimAt(tokens, first, '*') && !emptyPrefix) {
    return std::nullopt;
  }
  const std::size_t separator = first + 1u;
  const bool prefixed =
      SelectorDelimAt(tokens, separator, '|') && SelectorIdentAt(tokens, separator + 1u) != nullptr;
  const std::size_t localIndex = emptyPrefix ? first + 1u : (prefixed ? separator + 1u : first);
  const auto* local = SelectorIdentAt(tokens, localIndex);
  if (!local) {
    return std::nullopt;
  }
  const std::size_t end = localIndex + 1u;
  return SelectorAttributeTokenRange{localIndex, end, local->value};
}

void AppendAttributeMirrorReplacements(std::string_view text, const SourceRange& range,
                                       xml::XMLNode root, RecordingSelectorMirrors& mirrors,
                                       std::vector<CssTextReplacement>& replacements) {
  if (!range.start.offset || !range.end.offset) {
    return;
  }
  const std::size_t start = *range.start.offset;
  const auto tokens = tokenizeCss(text.substr(start, *range.end.offset - start));
  for (std::size_t i = 0; i < tokens.size(); ++i) {
    if (!tokens[i].token.is<css::Token::SquareBracket>()) {
      continue;
    }
    const auto attribute = FindSelectorAttributeTokenRange(tokens, i);
    if (!attribute) {
      continue;
    }
    auto [mirror, inserted] = mirrors.byLocalName.try_emplace(std::string(attribute->localName));
    if (inserted) {
      mirror->second = UniqueRecordingMarker(root, "data-donner-recording-original-attribute-" +
                                                       std::to_string(mirrors.byLocalName.size()));
    }
    replacements.push_back({.start = start + tokens[attribute->first].start,
                            .end = start + tokens[attribute->end - 1u].end,
                            .bytes = mirror->second});
  }
}

void RewriteRecordingAttributeSelectors(xml::XMLNode node, xml::XMLNode root,
                                        RecordingSelectorMirrors& mirrors) {
  RewriteRecordingSelectors(
      node, [&](std::string_view text, const SourceRange& range, const css::ComplexSelector&,
                std::vector<CssTextReplacement>& replacements) {
        AppendAttributeMirrorReplacements(text, range, root, mirrors, replacements);
      });
  for (auto child = node.firstChild(); child; child = child->nextSibling()) {
    if (child->type() == xml::XMLNode::Type::Element) {
      RewriteRecordingAttributeSelectors(*child, root, mirrors);
    }
  }
}

struct RecordingTextRuleMatches {
  std::span<RecordingTextOutline> outlines;
  std::string attribute;
  std::vector<std::string> matchedRules;
  std::size_t nextRule = 0;

  std::string replacementSelector(const css::ComplexSelector& selector, std::string_view original) {
    const std::string rule = std::to_string(nextRule++);
    bool matched = false;
    for (std::size_t i = 0; i < outlines.size(); ++i) {
      css::SelectorTraversalBudget budget;
      css::SelectorMatchOptions<svg::SVGElement> options;
      options.traversalBudget = &budget;
      if (selector.matchesPattern(outlines[i].text, options)) {
        matchedRules[i] += (matchedRules[i].empty() ? "" : " ") + rule;
        matched = true;
      }
    }
    // The original selector contributes its specificity. Its match on the original text is
    // recorded in the zero-specificity attribute condition; :where(*) always matches.
    return matched
               ? std::format(", :where([{}~=\"{}\"]):is(:where(*), {})", attribute, rule, original)
               : std::string();
  }
};

void AppendOutlineSelector(std::string_view text, const SourceRange& range,
                           const css::ComplexSelector& selector, const std::string& guard,
                           RecordingTextRuleMatches& matches,
                           std::vector<CssTextReplacement>& replacements) {
  if (selector.entries.empty() || !range.start.offset || !range.end.offset) {
    return;
  }
  const auto& subject = selector.entries.back().compoundSelector;
  if (std::ranges::any_of(subject.entries, [](const auto& part) {
        return std::holds_alternative<css::PseudoElementSelector>(part);
      })) {
    return;  // A pseudo-element rule cannot style the glyph path itself.
  }
  const auto start = *range.start.offset;
  const auto tokens = tokenizeCss(text.substr(start, *range.end.offset - start));
  const auto last = std::find_if(tokens.rbegin(), tokens.rend(), [](const TokenSpan& token) {
    return !token.token.is<css::Token::Whitespace>();
  });
  if (last != tokens.rend()) {
    const auto end = start + last->end;
    const auto rangeEnd = *range.end.offset;
    // Keep trailing selector comments separate from the generated functional pseudo-class.
    if (end < rangeEnd) {
      replacements.push_back(
          {.start = start, .end = start, .bytes = std::string(text.substr(end, rangeEnd - end))});
    }
    replacements.push_back(
        {.start = end,
         .end = rangeEnd,
         .bytes = guard + matches.replacementSelector(selector, text.substr(start, end - start))});
  }
}
}  // namespace

void PreserveRecordingTextSelectors(xml::XMLNode root, std::span<RecordingTextOutline> outlines,
                                    std::span<xml::XMLNode> stylesheets) {
  if (outlines.empty() || stylesheets.empty()) {
    return;
  }
  const std::string marker = UniqueRecordingMarker(root, "data-donner-recording-glyph");
  RecordingTextRuleMatches matches{outlines,
                                   UniqueRecordingMarker(root, "data-donner-recording-text-rules"),
                                   std::vector<std::string>(outlines.size())};
  for (auto& outline : outlines) {
    outline.group.setAttribute(std::string_view(marker), "");
    for (auto glyph = outline.group.firstChild(); glyph; glyph = glyph->nextSibling()) {
      glyph->setAttribute(std::string_view(marker), "");
    }
  }
  const std::string guard = std::format(":where(:not([{}]))", marker);
  for (auto sheet : stylesheets) {
    RewriteRecordingSelectors(sheet, [&](std::string_view text, const SourceRange& range,
                                         const css::ComplexSelector& selector,
                                         std::vector<CssTextReplacement>& replacements) {
      AppendOutlineSelector(text, range, selector, guard, matches, replacements);
    });
  }
  for (std::size_t i = 0; i < outlines.size(); ++i) {
    if (!matches.matchedRules[i].empty()) {
      outlines[i].group.setAttribute(std::string_view(matches.attribute), matches.matchedRules[i]);
    }
  }
}

xml::XMLNode CloneRecordingElement(xml::XMLDocument& doc, const xml::XMLNode& source) {
  return cloneElementWithRenames(doc, source, {});
}

xml::XMLNode InlineRecordingArtwork(xml::XMLDocument& doc, std::string_view id,
                                    const xml::XMLNode& root) {
  std::vector<std::string> ids;
  VectorSet<std::string> refs;
  collectFragmentIdsAndRefs(root, ids, refs);
  VectorMap<std::string, std::string> names;
  for (const auto& original : ids) {
    names.insertOrAssign(original, std::string(id) + "-" + original);
  }
  RecordingSelectorMirrors mirrors;
  auto copy = cloneElementWithRenames(doc, root, names);
  RewriteRecordingAttributeSelectors(copy, copy, mirrors);
  AddRecordingSelectorMirrors(root, copy, mirrors);
  if (!copy.getAttribute("viewBox")) {
    copy.setAttribute("viewBox", "0 0 " + copy.getAttribute("width").value_or(RcString("1")).str() +
                                     " " +
                                     copy.getAttribute("height").value_or(RcString("1")).str());
  }
  copy.setAttribute("width", "1");
  copy.setAttribute("height", "1");
  copy.setAttribute("preserveAspectRatio", "none");
  const std::string rootMarker = UniqueRecordingMarker(copy, "data-donner-recording-root");
  copy.setAttribute(std::string_view(rootMarker), "1");
  const std::string scopeMarker = SubtreeHasStyleElement(copy) && SubtreeHasShadowTreeHost(copy)
                                      ? UniqueRecordingMarker(copy, "data-donner-recording-scope")
                                      : std::string();
  ScopeRecordingStyle(copy, id, scopeMarker, rootMarker);
  auto group = xml::XMLNode::CreateElementNode(doc, "g");
  group.setAttribute("id", id);
  group.appendChild(copy);
  return group;
}

std::string MakeSessionSvgAsset(std::string_view id, std::string_view source) {
  auto parsed = xml::XMLParser::Parse(source);
  if (parsed.hasError()) {
    return {};
  }
  auto root = parsed.result().root().firstChild();
  while (root && root->type() != xml::XMLNode::Type::Element) {
    root = root->nextSibling();
  }
  if (!root) {
    return {};
  }
  xml::XMLDocument doc;
  auto written = xml::WriteXmlNode(InlineRecordingArtwork(doc, id, *root));
  return written.has_value() ? std::move(written).value() : std::string();
}

bool SubtreeHasStyleSnapshot(const xml::XMLNode& root, const StyleSnapshotMap& snapshots) {
  std::vector<xml::XMLNode> pending{root};
  while (!pending.empty()) {
    const xml::XMLNode current = pending.back();
    pending.pop_back();
    if (snapshots.contains(current.entityHandle().entity())) {
      return true;
    }
    for (auto child = current.firstChild(); child; child = child->nextSibling()) {
      if (child->type() == xml::XMLNode::Type::Element) {
        pending.push_back(*child);
      }
    }
  }
  return false;
}

std::optional<std::string> SerializeClipboardElement(const svg::SVGElement& element,
                                                     std::string_view source,
                                                     xml::XMLDocument& snapshotDocument,
                                                     const StyleSnapshotMap& snapshots) {
  const auto range = elementSourceRange(element, source);
  if (!range.has_value()) {
    return std::nullopt;
  }
  const std::optional<xml::XMLNode> sourceNode = xml::XMLNode::TryCast(element.entityHandle());
  if (sourceNode && SubtreeHasStyleSnapshot(*sourceNode, snapshots)) {
    auto written =
        xml::WriteXmlNode(cloneElementWithRenames(snapshotDocument, *sourceNode, {}, &snapshots));
    if (!written.has_value()) {
      return std::nullopt;
    }
    return std::move(written).value();
  }
  return std::string(source.substr(range->first, range->second - range->first));
}

bool IsGroupClipboardElement(const svg::SVGElement& element) {
  const xml::XMLQualifiedName tag = element.tagName();
  return tag.name == "g" || tag.name == "svg";
}

bool SelectionBelongsToDocument(const svg::SVGDocument& document,
                                std::span<const svg::SVGElement> elements) {
  const Registry* registry = &document.registry();
  return std::ranges::all_of(elements, [registry](const svg::SVGElement& element) {
    return element.belongsToRegistry(registry);
  });
}

std::optional<ShapeClipboardPayload> copySelectionToPayload(
    const svg::SVGDocument& document, const std::vector<svg::SVGElement>& selection) {
  if (selection.empty()) {
    return std::nullopt;
  }

  // Keep the style, XML and bounds snapshots on the same document revision. Geometry queries
  // can populate computed paths, so acquire write access before traversing the selection.
  [[maybe_unused]] const svg::DocumentWriteAccess access = document.writeAccess();
  if (!SelectionBelongsToDocument(document, selection)) {
    return std::nullopt;
  }

  const std::optional<StyleSnapshotMap> styleSnapshots = BuildStyleSnapshots(selection);
  if (!styleSnapshots) {
    return std::nullopt;
  }

  const std::string_view source = document.source();
  xml::XMLDocument snapshotDocument;

  ShapeClipboardPayload payload;
  std::string fragment;
  bool allGroups = true;
  bool serializedAny = false;

  for (const auto& element : selection) {
    std::optional<std::string> serialized =
        SerializeClipboardElement(element, source, snapshotDocument, *styleSnapshots);
    if (!serialized.has_value()) {
      continue;
    }
    fragment += *serialized;
    fragment.push_back('\n');
    payload.sourceElementIds.emplace_back(element.id().str());
    serializedAny = true;
    allGroups &= IsGroupClipboardElement(element);
  }

  if (!serializedAny) {
    return std::nullopt;
  }

  payload.svgFragment = std::move(fragment);
  payload.wasGroupSelection = allGroups;
  payload.documentBounds = combinedSelectionBounds(selection);
  return payload;
}

namespace {

/// \p id for a message: at most about 100 bytes, cut between UTF-8 characters.
std::string ShortenedId(std::string_view id) {
  constexpr std::size_t kMaxBytes = 100;
  if (id.size() <= kMaxBytes) {
    return std::string(id);
  }
  std::size_t end = kMaxBytes;
  while (end > 0 && (static_cast<unsigned char>(id[end]) & 0xC0) == 0x80) {
    --end;
  }
  return std::string(id.substr(0, end)) + "...";
}

}  // namespace

PasteShapesResult pasteShapes(svg::SVGDocument& document, const ShapeClipboardPayload& payload,
                              PastePlacement placement,
                              const std::optional<svg::SVGElement>& selectedGroup) {
  PasteShapesResult result;

  if (!document.hasSourceStore() || document.source().empty()) {
    result.error = "Paste failed: destination document has no source text.";
    return result;
  }

  // Parse the fragment inside a synthetic root once; malformed clipboard never mutates destination.
  std::optional<ParsedClipboardFragment> fragment = parseClipboardFragment(payload.svgFragment);
  if (!fragment.has_value()) {
    result.error = "Paste failed: clipboard does not contain valid SVG.";
    return result;
  }

  // Enumerate ids defined in the fragment and ids referenced by the fragment from the parsed DOM.
  std::vector<std::string> fragmentIds;
  VectorSet<std::string> referencedIds;
  for (auto child = fragment->rootNode.firstChild(); child.has_value();
       child = child->nextSibling()) {
    collectFragmentIdsAndRefs(*child, fragmentIds, referencedIds);
  }
  IdSet fragmentIdSet;
  fragmentIdSet.reserve(fragmentIds.size());
  for (const std::string& id : fragmentIds) {
    fragmentIdSet.insert(id);
  }

  // Collect ids already present in the destination document and perform the DOM insertion under a
  // single write-access guard so ConcurrentDom documents do not race with background render reads.
  [[maybe_unused]] svg::DocumentWriteAccess writeAccess = document.writeAccess();
  IdSet existingIds;
  collectIds(document.svgElement(), existingIds);

  // Reject unrepairable dangling references without mutating the destination document.
  if (const std::optional<std::string> missingRef =
          findMissingReference(referencedIds, fragmentIdSet, existingIds)) {
    result.error =
        "Paste failed: clipboard references missing element '#" + ShortenedId(*missingRef) + "'.";
    return result;
  }

  // Rename colliding fragment ids deterministically, skipping ids that a reference or selector
  // already names so a pasted element never captures a dangling reference. A scan that stops at
  // its limits only reserves what it saw; Paste keeps working on very large documents.
  ReferencedIds reserved = CollectReferencedIds(document);
  // An animation in the fragment may name a missing element, which no pasted element may become.
  collectAnimatedHrefIds(fragment->rootNode, reserved.ids);
  IdSet taken = existingIds;
  const VectorMap<std::string, std::string> renames =
      buildPasteIdRenames(fragmentIds, existingIds, taken, kPastedIdSuffix, &reserved);
  const std::string wrapperId = makePastedId("donner-paste", taken, kPastedIdSuffix, &reserved);
  result.pastedElementIds = resolvePastedElementIds(payload.sourceElementIds, renames, wrapperId);

  const svg::SVGElement parent = resolvePasteParent(document, placement, selectedGroup);
  svg::SVGGElement wrapper =
      buildPasteWrapperElement(document, fragment->rootNode, placement, wrapperId, renames);

  xml::ApplySourceEditResult insertResult = document.insertElement(parent, wrapper);
  if (!insertResult.applied || insertResult.diagnostic.has_value()) {
    result.error =
        insertResult.diagnostic.has_value()
            ? "Paste failed: " + std::string(insertResult.diagnostic->reason)
            : "Paste failed: could not insert pasted elements into destination document.";
    return result;
  }

  result.ok = true;
  result.wrapperElement = wrapper;
  result.sourceDeltas = std::move(insertResult.sourceDeltas);
  result.pastedElements = collectPastedElements(wrapper, result.pastedElementIds);
  return result;
}

bool CanCloneElement(const svg::SVGElement& element) {
  return element.withReadAccess([](const svg::DocumentReadAccess&, EntityHandle handle) {
    const std::optional<xml::XMLNode> node = xml::XMLNode::TryCast(handle);
    if (!node.has_value() || !node->tagName().namespacePrefix.empty()) {
      return false;
    }
    // The copy is built from an unknown element, so any SVG type could be created; the standalone
    // factory check stays to keep filter primitives and animation elements from being copied apart
    // from the parent that gives them meaning.
    bool hasFactory = false;
    svg::details::ElementFactory::VisitType(
        std::string_view(node->tagName().name), /*experimentalElementsEnabled=*/false,
        [&]<typename ElementT>() {
          hasFactory = requires(svg::SVGDocument& document) { ElementT::Create(document); };
        });
    return hasFactory;
  });
}

std::vector<svg::SVGElement> CloneElementsWithUniqueIds(
    svg::SVGDocument& document, std::span<const svg::SVGElement> originals,
    const DependentScanLimits& referenceScanLimits, std::string* refusalReason) {
  [[maybe_unused]] svg::DocumentWriteAccess writeAccess = document.writeAccess();
  // Check every original before creating anything, so a refusal leaves no detached copies.
  if (!SelectionBelongsToDocument(document, originals) ||
      !std::ranges::all_of(originals, CanCloneElement)) {
    return {};
  }
  const std::optional<StyleSnapshotMap> styleSnapshots =
      BuildStyleSnapshots(originals, refusalReason);
  if (!styleSnapshots) {
    return {};
  }
  std::vector<std::optional<xml::XMLNode>> sourceNodes;
  sourceNodes.reserve(originals.size());
  for (const svg::SVGElement& original : originals) {
    sourceNodes.push_back(xml::XMLNode::TryCast(original.entityHandle()));
  }

  // An id that a reference or selector names would capture the copy, so those are reserved; an
  // unscanned reference could name any new id, so an incomplete scan refuses.
  const ReferencedIds reserved = CollectReferencedIds(document, referenceScanLimits);
  if (!reserved.complete) {
    if (refusalReason != nullptr) {
      *refusalReason = std::string(kIncompleteReferenceScanRefusal);
    }
    return {};
  }
  IdSet existingIds;
  collectIds(document.svgElement(), existingIds);
  // One taken set across every copy, so two copies made together never pick the same new id.
  IdSet taken = existingIds;
  xml::XMLDocument destXml = document.xmlDocument();
  std::vector<svg::SVGElement> clones;
  clones.reserve(sourceNodes.size());
  for (const std::optional<xml::XMLNode>& sourceNode : sourceNodes) {
    std::vector<std::string> definedIds;
    VectorSet<std::string> referencedIds;
    collectFragmentIdsAndRefs(*sourceNode, definedIds, referencedIds);
    const VectorMap<std::string, std::string> renames =
        buildPasteIdRenames(definedIds, existingIds, taken, kDuplicatedIdSuffix, &reserved);
    // The copy's root is an element with its XML node created on its entity, so it can be inserted
    // with SVGDocument::insertElement. It starts as an unknown element with the source's tag:
    // inserting it builds it in place as its SVG type and parses its attributes the way a full
    // parse does (an image's href, a polygon's points, a viewBox), like the descendants, which
    // stay raw XML until then. A typed root would only get the generic attribute pass.
    const xml::XMLQualifiedNameRef tagName = sourceNode->tagName();
    const svg::SVGElement clone = svg::SVGUnknownElement::Create(document, tagName);
    xml::XMLNode cloneNode =
        xml::XMLNode::CreateElementNodeOn(destXml, clone.entityHandle(), tagName);
    copyElementContentsWithRenames(destXml, *sourceNode, cloneNode, renames, &*styleSnapshots);
    clones.push_back(clone);
  }
  return clones;
}

}  // namespace donner::editor
