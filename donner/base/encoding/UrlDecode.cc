#include "donner/base/encoding/UrlDecode.h"

#include <algorithm>
#include <string>

namespace donner {

namespace {

/// Check if a character is a valid hexadecimal digit.
bool IsHexDigit(char c) {
  return (c >= '0' && c <= '9') || (c >= 'A' && c <= 'F') || (c >= 'a' && c <= 'f');
}

/// Convert a hexadecimal digit to its numeric value.
uint8_t HexValue(char c) {
  if (c >= '0' && c <= '9') {
    return static_cast<uint8_t>(c - '0');
  } else if (c >= 'A' && c <= 'F') {
    return static_cast<uint8_t>(c - 'A' + 10);
  } else {  // c >= 'a' && c <= 'f'
    return static_cast<uint8_t>(c - 'a' + 10);
  }
}

}  // namespace

std::vector<uint8_t> UrlDecode(std::string_view urlEncodedString) {
  std::vector<uint8_t> decodedData;
  decodedData.reserve(urlEncodedString.size());

  // Process each byte in the input.
  for (size_t i = 0; i < urlEncodedString.size(); ++i) {
    const char byte = urlEncodedString[i];

    if (byte != '%') {
      // Append non-'%' bytes directly.
      decodedData.push_back(static_cast<uint8_t>(byte));
    } else {
      // Check if there are at least two more bytes.
      if (i + 2 < urlEncodedString.size() && IsHexDigit(urlEncodedString[i + 1]) &&
          IsHexDigit(urlEncodedString[i + 2])) {
        // Decode the two hexadecimal digits.
        const uint8_t highNibble = HexValue(urlEncodedString[i + 1]);
        const uint8_t lowNibble = HexValue(urlEncodedString[i + 2]);
        const uint8_t decodedByte = static_cast<uint8_t>((highNibble << 4) | lowNibble);
        decodedData.push_back(decodedByte);
        i += 2;  // Skip the next two bytes.
      } else {
        // Either there are not two bytes remaining, or the bytes are not valid hex digits.
        // Append '%' as literal.
        decodedData.push_back(static_cast<uint8_t>('%'));
      }
    }
  }

  return decodedData;
}

RcString StripUrlWhitespace(const RcString& url) {
  const auto isKept = [](char c) { return c == '\0' || static_cast<unsigned char>(c) > 0x20; };
  const std::string_view authored(url);
  const auto first = std::find_if(authored.begin(), authored.end(), isKept);
  const auto last = std::find_if(authored.rbegin(), authored.rend(), isKept).base();
  if (first == authored.end()) {
    return RcString();
  }

  const RcString trimmed =
      url.substr(static_cast<size_t>(first - authored.begin()), static_cast<size_t>(last - first));
  constexpr std::string_view kTabOrNewline = "\t\n\r";
  const std::string_view view(trimmed);
  if (view.starts_with("data:") || view.find_first_of(kTabOrNewline) == std::string_view::npos) {
    return trimmed;
  }

  std::string result(view);
  std::erase_if(result, [&](char c) { return kTabOrNewline.find(c) != std::string_view::npos; });
  return RcString(result);
}

}  // namespace donner
