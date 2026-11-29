#include "donner/base/xml/XMLIncrementalParser.h"

#include <cstddef>
#include <limits>
#include <string>

#include "donner/base/FileOffset.h"
#include "donner/base/ParseDiagnostic.h"
#include "donner/base/xml/XMLParser.h"

namespace donner::xml {

ParseResult<XMLDocument> XMLIncrementalParser::ParseAttribute(std::string_view attributeSource) {
  return ParseAttribute(attributeSource, XMLParser::Options());
}

ParseResult<XMLDocument> XMLIncrementalParser::ParseAttribute(std::string_view attributeSource,
                                                              const XMLParser::Options& options) {
  if (attributeSource.size() > options.maximumInputSize) {
    return ParseDiagnostic::Error("XML source exceeds maximum input size", FileOffset::Offset(0));
  }
  constexpr std::size_t kWrapperBytes = 8;  // "<node " + "/>"
  std::string fragment;
  fragment.reserve(attributeSource.size() + kWrapperBytes);
  fragment.append("<node ");
  fragment.append(attributeSource);
  fragment.append("/>");
  XMLParser::Options fragmentOptions = options;
  if (fragmentOptions.maximumInputSize <= std::numeric_limits<std::size_t>::max() - kWrapperBytes) {
    fragmentOptions.maximumInputSize += kWrapperBytes;
  } else {
    fragmentOptions.maximumInputSize = std::numeric_limits<std::size_t>::max();
  }
  return XMLParser::Parse(fragment, fragmentOptions);
}

ParseResult<XMLDocument> XMLIncrementalParser::ParseOpeningTag(std::string_view openingTagSource) {
  return ParseOpeningTag(openingTagSource, XMLParser::Options());
}

ParseResult<XMLDocument> XMLIncrementalParser::ParseOpeningTag(std::string_view openingTagSource,
                                                               const XMLParser::Options& options) {
  // Ordering invariant: the ceiling is enforced before the well-formedness check and the copy.
  if (openingTagSource.size() > options.maximumInputSize) {
    return ParseDiagnostic::Error("XML source exceeds maximum input size", FileOffset::Offset(0));
  }

  if (openingTagSource.empty() || openingTagSource.back() != '>') {
    return ParseDiagnostic::Error("Opening tag is missing '>'", FileOffset::Offset(0));
  }

  std::string fragment(openingTagSource);
  const bool addedSyntheticSlash = fragment.size() < 2 || fragment[fragment.size() - 2] != '/';
  if (addedSyntheticSlash) {
    fragment.insert(fragment.end() - 1, '/');
  }

  XMLParser::Options fragmentOptions = options;
  // The synthetic slash is not caller input, so it is not charged against the caller's ceiling.
  if (addedSyntheticSlash &&
      fragmentOptions.maximumInputSize < std::numeric_limits<std::size_t>::max()) {
    ++fragmentOptions.maximumInputSize;
  }
  return XMLParser::Parse(fragment, fragmentOptions);
}

ParseResult<XMLDocument> XMLIncrementalParser::ParsePcdata(std::string_view textSource) {
  return ParsePcdata(textSource, XMLParser::Options());
}

ParseResult<XMLDocument> XMLIncrementalParser::ParsePcdata(std::string_view textSource,
                                                           const XMLParser::Options& options) {
  if (textSource.size() > options.maximumInputSize) {
    return ParseDiagnostic::Error("XML source exceeds maximum input size", FileOffset::Offset(0));
  }
  constexpr std::size_t kWrapperBytes = 13;  // "<node>" + "</node>"
  std::string fragment;
  fragment.reserve(textSource.size() + kWrapperBytes);
  fragment.append("<node>");
  fragment.append(textSource);
  fragment.append("</node>");
  XMLParser::Options fragmentOptions = options;
  if (fragmentOptions.maximumInputSize <= std::numeric_limits<std::size_t>::max() - kWrapperBytes) {
    fragmentOptions.maximumInputSize += kWrapperBytes;
  } else {
    fragmentOptions.maximumInputSize = std::numeric_limits<std::size_t>::max();
  }
  return XMLParser::Parse(fragment, fragmentOptions);
}

ParseResult<XMLDocument> XMLIncrementalParser::ParseTextLikeNode(std::string_view nodeSource) {
  return ParseTextLikeNode(nodeSource, XMLParser::Options::ParseAll());
}

ParseResult<XMLDocument> XMLIncrementalParser::ParseTextLikeNode(
    std::string_view nodeSource, const XMLParser::Options& options) {
  XMLParser::Options fragmentOptions = options;
  fragmentOptions.parseComments = true;
  fragmentOptions.parseProcessingInstructions = true;
  return XMLParser::Parse(nodeSource, fragmentOptions);
}

ParseResult<XMLDocument> XMLIncrementalParser::ParseElement(std::string_view elementSource) {
  return XMLParser::Parse(elementSource);
}

ParseResult<XMLDocument> XMLIncrementalParser::ParseElement(std::string_view elementSource,
                                                            const XMLParser::Options& options) {
  return XMLParser::Parse(elementSource, options);
}

}  // namespace donner::xml
