#include "donner/base/parser/DataUrlParser.h"

#include "donner/base/StringUtils.h"
#include "donner/base/encoding/Base64.h"
#include "donner/base/encoding/UrlDecode.h"

namespace donner::parser {

std::variant<DataUrlParser::Result, DataUrlParserError> DataUrlParser::Parse(std::string_view uri) {
  return Parse(uri, Options{});
}

std::variant<DataUrlParser::Result, DataUrlParserError> DataUrlParser::Parse(
    std::string_view uri, const Options& options) {
  if (uri.size() > options.maximumInputSize) {
    return DataUrlParserError::InputTooLarge;
  }

  constexpr std::string_view dataPrefix = "data:";
  if (!StringUtils::StartsWith(uri, dataPrefix) && uri.size() > options.maximumExternalUrlSize) {
    return DataUrlParserError::InputTooLarge;
  }

  Result result;

  // If the URI is of format "data:image/png;base64,...", it is a data URL.
  if (!StringUtils::StartsWith(uri, dataPrefix)) {
    result.kind = Result::Kind::ExternalUrl;
    result.payload = RcString(uri);
    return result;
  }

  // The first '#' starts the fragment, which is not part of the data. A '#' in the data is "%23".
  std::string_view remaining = uri.substr(dataPrefix.size());
  remaining = remaining.substr(0, remaining.find('#'));

  result.kind = Result::Kind::Data;

  const size_t commaPos = remaining.find(',');
  if (commaPos == std::string_view::npos) {
    return DataUrlParserError::InvalidDataUrl;
  }

  const std::string_view metadata = remaining.substr(0, commaPos);
  std::string_view payload = remaining.substr(commaPos + 1);

  std::string_view mimeTypePart = metadata;
  bool isBase64 = false;
  if (metadata.ends_with(";base64")) {
    isBase64 = true;
    mimeTypePart.remove_suffix(7);
  }

  if (!mimeTypePart.empty()) {
    if (const size_t semicolonPos = mimeTypePart.find(';');
        semicolonPos != std::string_view::npos) {
      result.mimeType = std::string(mimeTypePart.substr(0, semicolonPos));
    } else {
      result.mimeType = std::string(mimeTypePart);
    }
  }

  if (isBase64) {
    auto maybeLoadedData = DecodeBase64Data(payload);
    if (maybeLoadedData.hasResult()) {
      result.payload = std::move(maybeLoadedData.result());
    } else {
      return DataUrlParserError::InvalidDataUrl;
    }
  } else {
    result.payload = UrlDecode(payload);
  }

  return result;
}

}  // namespace donner::parser
