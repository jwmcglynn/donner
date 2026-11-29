#pragma once
/// @file

#include <string_view>

#include "donner/base/ParseResult.h"
#include "donner/base/xml/XMLDocument.h"
#include "donner/base/xml/XMLParser.h"

namespace donner::xml {

/**
 * Parser entry points for source-edit fragments.
 *
 * These helpers parse the bounded XML scopes used by \ref XMLDocument::applySourceEdit. Returned
 * documents own a temporary source store whose source locations are relative to the parsed
 * fragment; callers that install the parsed metadata into a live document must offset those ranges
 * by the fragment's source offset.
 */
class XMLIncrementalParser {
public:
  /**
   * Parse one attribute source fragment by wrapping it in a synthetic element.
   *
   * @param attributeSource Source bytes such as `fill="red"`.
   * @return Parsed temporary XML document, or a parse diagnostic.
   */
  static ParseResult<XMLDocument> ParseAttribute(std::string_view attributeSource);

  /** Parse one attribute source fragment using explicit XML parser resource limits. */
  static ParseResult<XMLDocument> ParseAttribute(std::string_view attributeSource,
                                                 const XMLParser::Options& options);

  /**
   * Parse one opening tag source fragment.
   *
   * The opening tag is converted to a self-closing tag when needed so attributes can be parsed
   * without reparsing the element body.
   *
   * @param openingTagSource Source bytes such as `<rect fill="red">`.
   * @return Parsed temporary XML document, or a parse diagnostic.
   */
  static ParseResult<XMLDocument> ParseOpeningTag(std::string_view openingTagSource);

  /**
   * Parse one opening tag using explicit XML parser resource limits.
   *
   * \ref XMLParser::Options::maximumInputSize bounds \p openingTagSource itself, and the single
   * synthetic self-closing slash inserted while normalizing the tag is not charged against it.
   *
   * @param openingTagSource Source bytes such as `<rect fill="red">`.
   * @param options XML parser resource limits to apply. Every limit other than the input-size
   *   ceiling is forwarded unchanged.
   * @return Parsed temporary XML document, or a parse diagnostic.
   */
  static ParseResult<XMLDocument> ParseOpeningTag(std::string_view openingTagSource,
                                                  const XMLParser::Options& options);

  /**
   * Parse parsed-character-data source by wrapping it in a synthetic element.
   *
   * @param textSource Source bytes from an element text span.
   * @return Parsed temporary XML document, or a parse diagnostic.
   */
  static ParseResult<XMLDocument> ParsePcdata(std::string_view textSource);

  /** Parse parsed-character-data source using explicit XML parser resource limits. */
  static ParseResult<XMLDocument> ParsePcdata(std::string_view textSource,
                                              const XMLParser::Options& options);

  /**
   * Parse one raw text-like node source fragment.
   *
   * This is used for CDATA sections, XML comments, and processing instructions.
   *
   * @param nodeSource Source bytes for the complete text-like node.
   * @return Parsed temporary XML document, or a parse diagnostic.
   */
  static ParseResult<XMLDocument> ParseTextLikeNode(std::string_view nodeSource);

  /** Parse one raw text-like node source fragment using explicit XML parser resource limits. */
  static ParseResult<XMLDocument> ParseTextLikeNode(std::string_view nodeSource,
                                                    const XMLParser::Options& options);

  /**
   * Parse one element subtree source fragment.
   *
   * @param elementSource Source bytes for the complete element subtree.
   * @return Parsed temporary XML document, or a parse diagnostic.
   */
  static ParseResult<XMLDocument> ParseElement(std::string_view elementSource);

  /** Parse one element subtree using explicit XML parser resource limits. */
  static ParseResult<XMLDocument> ParseElement(std::string_view elementSource,
                                               const XMLParser::Options& options);
};

}  // namespace donner::xml
