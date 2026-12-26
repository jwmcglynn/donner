#pragma once

#include <optional>
#include <utility>
#include <vector>

#include "donner/base/FileOffset.h"
#include "donner/base/ParseDiagnostic.h"
#include "donner/base/ParseWarningSink.h"
#include "donner/base/Utils.h"
#include "donner/base/parser/LineOffsets.h"
#include "donner/base/xml/XMLNode.h"
#include "donner/base/xml/XMLQualifiedName.h"
#include "donner/svg/parser/SVGParser.h"

namespace donner::svg::parser {

/**
 * Contains the start location within a string where a subparser was invoked, used for remapping
 * errors back to their original text.
 */
struct ParserOrigin {
  /// 0-based offset into the string where the subparser started.
  size_t startOffset;

  /**
   * Create a ParserOrigin with the given start offset.
   *
   * @param offset 0-based offset into the string where the subparser started.
   */
  static ParserOrigin StartOffset(size_t offset) { return ParserOrigin{offset}; }
};

/**
 * Stores the current state of \ref SVGParser during parsing. Used to add parse warnings and
 * store global state like the parsing options.
 */
class SVGParserContext {
public:
  /**
   * Construct a new context for the given input string.
   *
   * @param input Input string.
   * @param warningSink Sink to collect warnings encountered during parsing.
   * @param options Options for parsing.
   */
  SVGParserContext(std::string_view input UTILS_LIFETIME_BOUND, ParseWarningSink& warningSink,
                   const SVGParser::Options& options)
      : input_(input), warningSink_(warningSink), options_(options) {}

  /// Get the parser options.
  const SVGParser::Options& options() const { return options_; }

  /**
   * Set the XML document's default namespace prefix, such as "http://www.w3.org/2000/svg".
   *
   * @param namespacePrefix The default namespace prefix, such as "http://www.w3.org/2000/svg".
   */
  void setNamespacePrefix(const RcString& namespacePrefix) { namespacePrefix_ = namespacePrefix; }

  /// Get the XML document's default namespace prefix, such as "http://www.w3.org/2000/svg".
  std::string_view namespacePrefix() const UTILS_LIFETIME_BOUND { return namespacePrefix_; }

  /**
   * Remap a parse error from a subparser back to the original input string, translating the line
   * numbers.
   *
   * @param error Error to remap.
   * @param origin Origin of the subparser.
   * @return ParseDiagnostic Remapped error.
   */
  ParseDiagnostic fromSubparser(ParseDiagnostic&& error, ParserOrigin origin) {
    // LineInfo::offsetOnLine is a column within its line, not a byte offset into the file.
    // fileOffset() computes both halves consistently; passing the line's own start offset as the
    // column instead shifts every diagnostic on line 2 or later by the length of all preceding
    // lines.
    const FileOffset parentOffset = lineOffsets().fileOffset(origin.startOffset);

    ParseDiagnostic newError = std::move(error);
    newError.range.start = newError.range.start.addParentOffset(parentOffset);
    newError.range.end = newError.range.end.addParentOffset(parentOffset);
    return newError;
  }

  /**
   * Add a warning to the list of warnings.
   *
   * @param warning Warning to add.
   */
  void addWarning(ParseDiagnostic&& warning) { warningSink_.add(std::move(warning)); }

  /// Whether the document parser collects diagnostics.
  bool warningsEnabled() const { return warningSink_.isEnabled(); }

  /// Mutable warning sink receiving diagnostics.
  ParseWarningSink& warningSink() { return warningSink_; }

  /// Warnings collected so far, in the order they were added.
  const std::vector<ParseDiagnostic>& warnings() const { return warningSink_.warnings(); }

  /**
   * Restrict attribute parsing to type-specific attributes: an attribute that falls through to
   * the common attribute path (presentation, conditional-processing and generic attributes) is
   * left alone and only recorded, see \ref fellThroughToCommonAttributes.
   *
   * @param typedOnly Whether to skip common attributes.
   */
  void setTypedAttributesOnly(bool typedOnly) { typedAttributesOnly_ = typedOnly; }

  /// Whether attribute parsing skips common attributes, see \ref setTypedAttributesOnly.
  bool typedAttributesOnly() const { return typedAttributesOnly_; }

  /// Records that an attribute fell through to the common attribute path.
  void noteCommonAttributeFallThrough() { fellThroughToCommonAttributes_ = true; }

  /// Returns whether an attribute fell through to the common attribute path since the last call,
  /// and clears the record.
  bool takeCommonAttributeFallThrough() {
    return std::exchange(fellThroughToCommonAttributes_, false);
  }

  /**
   * Forward recovered parser diagnostics directly, preserving bounded sink refusal flags.
   *
   * @param warnings Diagnostics whose semantic failure has already been recovered.
   */
  void addRecoverableWarnings(ParseWarningSink&& warnings) {
    warningSink_.merge(std::move(warnings));
  }

  /**
   * Annotate a known document source range when original input is available.
   *
   * @param range Range already mapped to document source bytes.
   * @return Range with document line information, or unchanged for source-less documents.
   */
  SourceRange documentSourceRange(SourceRange range) const {
    return input_.empty() ? range : addLineInfo(range);
  }

  /**
   * Add a warning from a subparser to the list of warnings, remapping the error back to the
   * original input string.
   *
   * @param warning Warning to add.
   * @param origin Origin of the subparser.
   */
  void addSubparserWarning(ParseDiagnostic&& warning, ParserOrigin origin) {
    // Remapping builds the line table over the whole input, so skip it when warnings are dropped.
    warningSink_.add([&] { return fromSubparser(std::move(warning), origin); });
  }

  /**
   * Get the location of an element's attribute in the input string, from an XMLNode.
   *
   * @param node Node containing the attribute.
   * @param attributeName Name of the attribute.
   * @return std::optional<size_t> Offset of the element's attribute in the input string.
   */
  std::optional<SourceRange> getAttributeLocation(
      const xml::XMLNode& node, const xml::XMLQualifiedNameRef& attributeName) const {
    return addLineInfo(node.getAttributeLocation(input_, attributeName));
  }

  /**
   * Get the location of an element's attribute in the input string, from an SVGElement.
   *
   * @param element Element containing the attribute.
   * @param attributeName Name of the attribute.
   * @return std::optional<size_t> Offset of the element's attribute in the input string.
   */
  std::optional<SourceRange> getAttributeLocation(
      const SVGElement& element, const xml::XMLQualifiedNameRef& attributeName) const {
    // Convert the SVGElement into an XMLNode.
    if (auto maybeNode = xml::XMLNode::TryCast(EntityHandle(element.entityHandle()))) {
      xml::XMLNode node = maybeNode.value();
      return addLineInfo(node.getAttributeLocation(input_, attributeName));
    }
    return std::nullopt;
  }

  /**
   * Create a \ref ParserOrigin for the given substring, where \p substring is within the XML
   * parser's original string.
   *
   * @param substring Substring within the XML parser's original string.
   */
  ParserOrigin parserOriginFrom(std::string_view substring) const {
    if (substring.begin() > input_.begin() && substring.end() < input_.end()) {
      return ParserOrigin::StartOffset(substring.begin() - input_.begin());
    } else {
      return ParserOrigin::StartOffset(0);
    }
  }

  /**
   * Return line numbers for the given offset.
   *
   * For example, given a string: "abc\n123", offsets 0-3 would be considered line 1, and offsets
   * after 4 (corresponding to the index of '1'), would be line 2. Values beyond the length of the
   * string return the last line number.
   *
   * @param offset Character index.
   * @return size_t Line number, 1-indexed.
   */
  size_t offsetToLine(size_t offset) const { return lineOffsets().offsetToLine(offset); }

  /**
   * Returns the offset of a given 1-indexed line number.
   *
   * @param line Line number, 1-indexed.
   */
  size_t lineOffset(size_t line) const { return lineOffsets().lineOffset(line); }

private:
  /**
   * Return the newline table for the input string, scanning the input on first use.
   *
   * Scanning is deferred because a successful parse never needs line or column numbers: they are
   * only used to place diagnostics. Building the table in the constructor charged every parse for
   * a full pass over the source plus the vector it fills, whether or not a single warning was
   * emitted. The table is a pure function of the (immutable) input string, so the deferred result
   * is identical to the eager one.
   */
  const donner::parser::LineOffsets& lineOffsets() const {
    if (!lineOffsets_.has_value()) {
      lineOffsets_.emplace(input_);
    }
    return *lineOffsets_;
  }

  SourceRange addLineInfo(SourceRange range) const {
    return SourceRange{
        addLineInfo(range.start),
        addLineInfo(range.end),
    };
  }

  std::optional<SourceRange> addLineInfo(std::optional<SourceRange> range) const {
    if (!range.has_value()) {
      return std::nullopt;
    }

    return addLineInfo(*range);
  }

  FileOffset addLineInfo(FileOffset offset) const {
    if (!offset.offset.has_value()) {
      return offset;
    }

    return lineOffsets().fileOffset(*offset.offset);
  }

  /// Original string containing the XML text, used for remapping errors.
  std::string_view input_;

  /// Offsets of the start of each line in the input string, computed on first use.
  mutable std::optional<donner::parser::LineOffsets> lineOffsets_;

  /// Sink to collect warnings encountered during parsing.
  ParseWarningSink& warningSink_;

  /// Options for parsing.
  SVGParser::Options options_;

  /// The XML document's default namespace prefix, such as "http://www.w3.org/2000/svg".
  RcString namespacePrefix_;

  /// Whether attribute parsing skips common attributes.
  bool typedAttributesOnly_ = false;
  /// Whether an attribute fell through to the common attribute path since the last query.
  bool fellThroughToCommonAttributes_ = false;
};

}  // namespace donner::svg::parser
