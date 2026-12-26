#pragma once
/// @file

#include <cstddef>
#include <cstdint>
#include <optional>
#include <string_view>
#include <vector>

#include "donner/base/ParseResult.h"
#include "donner/base/ParseWarningSink.h"
#include "donner/base/xml/XMLDocument.h"
#include "donner/base/xml/XMLNode.h"

namespace donner::xml {

/// Source offsets of an opening tag or XML declaration.
struct XMLOpeningTagLocation {
  std::size_t start = 0;       ///< Offset of `<`.
  std::size_t closeStart = 0;  ///< Offset of the closing `>`, `/>` or `?>`.
  std::size_t end = 0;         ///< Offset after the closing `>`.
  bool selfClosing = false;    ///< Whether the tag ends in `/>`.
};

/**
 * Parses an XML document from UTF-8 or UTF-16 bytes.
 *
 * UTF-16LE and UTF-16BE inputs (with a BOM, or BOM-less starting with a UTF-16 XML declaration)
 * are detected and transcoded to UTF-8 before parsing, while enforcing the input-size limit and
 * rejecting odd byte counts, unpaired surrogates, and invalid XML characters. An encoding
 * declaration, when present, must match the detected wire encoding (UTF-8 for UTF-8 inputs;
 * UTF-16 or the matching UTF-16LE/UTF-16BE label for UTF-16 inputs); mismatched or other legacy
 * declared encodings return an unsupported-input error. Raw character decoding and XML character
 * validation precede declaration parsing, so invalid bytes report that error before an unsupported
 * encoding declaration. Malformed UTF-8 is rejected in every context, including names; a correctly
 * encoded Unicode replacement character remains valid.
 *
 * The document tree will remain valid as long as the returned \ref XMLDocument is alive.
 */
class XMLParser {
public:
  /**
   * Options to modify the parsing behavior.
   */
  struct Options {
    /// Default tree-node envelope sized for downstream ECS/style allocation on desktop and Wasm.
    static constexpr uint64_t kDefaultMaximumElements = 65'536;
    /// Default aggregate attribute envelope retained across one document.
    static constexpr uint64_t kDefaultMaximumTotalAttributes = 100'000;
    /// Default maximum element nesting depth.
    static constexpr int kDefaultMaximumNestingDepth = 256;
    /// Default options.
    constexpr Options() {}

    /// Compare parser behavior and all resource limits.
    bool operator==(const Options&) const = default;

    /// Maximum encoded XML input bytes accepted before parsing.
    size_t maximumInputSize = 16 * 1024 * 1024;

    /**
     * Parse all nodes in the XML document, including comments, the doctype node, and processing
     * instructions.
     */
    static Options ParseAll() {
      Options options;
      options.parseComments = true;
      options.parseCustomEntities = true;
      options.parseProcessingInstructions = true;
      return options;
    }

    /**
     * Parse comments in the XML document, e.g. `<!-- ... -->`. If this flag is set to true,
     * comments will be parsed as \ref donner::xml::XMLNode::Type::Comment nodes added to the
     * document tree.
     */
    bool parseComments = false;

    /**
     * Parse the doctype node in the XML document, e.g. `<!DOCTYPE ...>`. If this flag is set to
     * true, the doctype node will be parsed as a \ref donner::xml::XMLNode::Type::DocType node
     * added to the document tree.
     */
    bool parseDoctype = true;

    /**
     * Parse custom entities in the XML document, e.g. `<!ENTITY ...>`. If this flag is set to true,
     * custom entities will be parsed and translated in the document tree.
     */
    bool parseCustomEntities = false;

    /**
     * Parse processing instructions in the XML document, e.g. `<?php ... ?>`. If this flag is set
     * to true, processing instructions will be parsed as \ref
     * donner::xml::XMLNode::Type::ProcessingInstruction nodes added to the document tree.
     */
    bool parseProcessingInstructions = false;

    /**
     * Disable entity translation during parsing. If this flag is set to true, built-in entities
     * such as `&amp;` and `&lt;` will not be translated to their respective characters.
     */
    bool disableEntityTranslation = false;

    /**
     * Maximum nesting depth allowed while expanding entities. Defaults to 64. Failing to stay
     * under this limit will cause parsing to fail with a resource exhaustion error.
     */
    int maxEntityDepth = 64;

    /**
     * Maximum total custom general and parameter entity substitutions allowed for a single
     * document parse. Defaults to 1'000. Predefined XML entities (`&amp;`, `&lt;`, `&gt;`,
     * `&apos;`, `&quot;`) and numeric character references (`&#...;`, `&#x...;`) cannot amplify
     * input and do not count toward this limit. Failing to stay under this limit will cause
     * parsing to fail with a resource exhaustion error.
     */
    uint64_t maxEntitySubstitutions = 1'000;

    /**
     * Maximum total number of elements (and other retained non-whitespace tree nodes) allowed in
     * a single document parse. Defaults to 65'536, bounding downstream ECS and computed-style
     * storage as well as the XML tree itself. Ignored comments/PIs and whitespace-only text nodes
     * do not count toward this limit. Failing to stay under this limit causes parsing to fail
     * with a resource exhaustion error.
     */
    uint64_t maxElements = kDefaultMaximumElements;

    /**
     * Maximum number of attributes permitted on a single element. Defaults to 1'000, which is
     * far more than any realistic SVG needs. Refuses the "billion-attribute" expansion where
     * an attacker piles thousands of attributes onto a single tag to amplify per-attribute
     * callback / validation work.
     */
    uint64_t maxAttributesPerElement = 1'000;

    /** Maximum attributes retained across the whole document. */
    uint64_t maxTotalAttributes = kDefaultMaximumTotalAttributes;

    /** Maximum entity declarations retained from a document type definition. */
    uint64_t maxEntityDeclarations = 1'024;

    /** Maximum aggregate entity-name and replacement bytes retained. */
    uint64_t maxEntityDeclarationBytes = 1024 * 1024;

    /**
     * Maximum element nesting depth in the parsed tree. Defaults to 256. This is the
     * structural depth of `<a><b><c>...</c></b></a>`, orthogonal to \ref maxEntityDepth.
     * Exceeding it causes parsing to fail with a resource exhaustion error - this protects
     * both the parser (which recurses into `parseNodeContents`) and later consumers
     * (CSS cascade, renderers) from unbounded stacks.
     */
    int maxNestingDepth = kDefaultMaximumNestingDepth;
  };

  /**
   * Parse an XML string with the given options.
   *
   * By default, the parser keeps the doctype node but ignores comments and processing
   * instructions. To change which of these nodes are parsed, configure the flags within
   * \ref Options.
   *
   * The input-size limit is checked first, then UTF-16 inputs are detected and transcoded to
   * UTF-8 (or raw UTF-8 bytes are validated directly) and XML characters are validated before
   * allocating parser-owned source and tree state. Ignored comments and processing instructions
   * are validated too. Invalid input returns an error without a document.
   *
   * The document tree will remain valid as long as the returned \ref XMLDocument is alive.
   *
   * @param str XML data to parse. Will not be modified.
   * @param options Options to modify the parsing behavior.
   * @return ParseResult containing the parsed XMLDocument, or an error if parsing failed.
   */
  static ParseResult<XMLDocument> Parse(std::string_view str, const Options& options = Options());

  /**
   * Parse an XML string with the given options, collecting warnings for accepted well-formedness
   * issues (such as duplicate attributes, undeclared or malformed entities, `<` in attribute
   * values, `--` in comments, `]]>` in text, missing whitespace between attributes, misplaced or
   * duplicate DOCTYPE declarations, and invalid `xml`/`xmlns` namespace declarations).
   *
   * @param str XML data to parse. Will not be modified.
   * @param warningSink Sink that receives non-fatal well-formedness warnings.
   * @param options Options to modify the parsing behavior.
   * @return ParseResult containing the parsed XMLDocument, or an error if parsing failed.
   */
  static ParseResult<XMLDocument> Parse(std::string_view str, ParseWarningSink& warningSink,
                                        const Options& options = Options());

  /// Original source parser policy with any subsequently tightened document ceilings.
  /// Returns nullopt after source replacement or when the original policy is unavailable.
  /// @param document Source-backed document whose owner may need a full reparse.
  static std::optional<Options> SourceOptions(const XMLDocument& document);

  /**
   * Parse the XML attributes and get the source location of a specific attribute.
   *
   * For example, for the following XML:
   * ```xml
   * <root>
   *   <child attr="Hello, world!">
   * </root>
   * ```
   *
   * The SourceRange for the `attr` attribute should contain the substring `attr="Hello,
   * world!"`
   *
   * @param str XML data to parse. Will not be modified.
   * @param elementStartOffset Start offset of the element in the input string, pointing at its
   *   `<`.
   * @param attributeName Name of the attribute to find.
   * @return The source range of the attribute in the input string, or std::nullopt if the
   * attribute was not found, \p elementStartOffset is unresolved or out of range, or the opening
   * tag is malformed.
   */
  static std::optional<SourceRange> GetAttributeLocation(std::string_view str,
                                                         FileOffset elementStartOffset,
                                                         const XMLQualifiedNameRef& attributeName);

  /**
   * Find where the tag that starts at an offset ends, ignoring any `>` in a quoted value. The rest
   * of the tag may be malformed.
   *
   * @param source XML source text.
   * @param tagStart Offset of the `<` of the tag.
   * @return Offset after the closing `>`, or std::nullopt if there is no `<` at \p tagStart, a
   *   quote is not closed, or another `<` comes first.
   */
  static std::optional<std::size_t> FindOpeningTagEnd(std::string_view source,
                                                      std::size_t tagStart);

  /**
   * Locate the opening tag or XML declaration of a node. The attributes may be malformed.
   *
   * @param source XML source text.
   * @param tagStart Offset of the `<` of the tag.
   * @param tagName Expected name of the tag. Not used for an XML declaration.
   * @param type Type of the node, which is either an element or an XML declaration.
   * @return Location of the tag, or std::nullopt if the text at \p tagStart is not such a tag.
   */
  static std::optional<XMLOpeningTagLocation> GetOpeningTagLocation(
      std::string_view source, std::size_t tagStart, const XMLQualifiedNameRef& tagName,
      XMLNode::Type type);

  /**
   * Locate the value of an attribute whose source range is known.
   *
   * @param source XML source text.
   * @param attributeRange Range of the attribute, such as `fill="red"`.
   * @param attributeName Expected name of the attribute.
   * @return Location of the attribute and its value, or std::nullopt if the range is not exactly
   *   one quoted attribute with this name.
   */
  static std::optional<XMLAttributeSourceLocation> GetAttributeValueLocation(
      std::string_view source, const SourceRange& attributeRange,
      const XMLQualifiedNameRef& attributeName);

  /**
   * Check that a string is exactly one complete opening tag, such as `<rect fill="red"/>`, or one
   * complete XML declaration.
   *
   * @param str Text to check, from `<` up to and including `>`.
   * @param tagName Expected name of the tag, which is `xml` for an XML declaration.
   * @return true if \p str is one well-formed opening tag with this name and nothing else.
   */
  static bool IsCompleteOpeningTag(std::string_view str, const XMLQualifiedNameRef& tagName);

  /// A single parsed pseudo-attribute (`name="value"`) from a processing instruction such as
  /// `<?xml-stylesheet ...?>`.
  struct XMLPseudoAttribute {
    RcString name;   ///< Pseudo-attribute name.
    RcString value;  ///< Decoded pseudo-attribute value.
  };

  /**
   * Parse W3C XML pseudo-attributes from a processing instruction data payload using the shared
   * XML attribute and predefined-entity parser.
   *
   * Rejects malformed syntax, namespace-prefixed names, duplicate names, unseparated attributes,
   * unescaped `<`, custom/unknown entity references, and payloads exceeding \p maxAttributes.
   *
   * @param data Processing instruction data payload.
   * @param maxAttributes Maximum number of pseudo-attributes permitted.
   * @return Parsed pseudo-attributes in source order, or `std::nullopt` if malformed or
   *   exceeding \p maxAttributes.
   */
  static std::optional<std::vector<XMLPseudoAttribute>> ParsePseudoAttributes(
      std::string_view data, std::size_t maxAttributes = 64);
};

}  // namespace donner::xml
