#include "donner/base/encoding/UrlDecode.h"

#include <algorithm>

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

std::string EncodeUrlFragment(std::string_view text) {
  constexpr std::string_view kHexDigits = "0123456789ABCDEF";
  std::string result;
  result.reserve(text.size());
  for (size_t i = 0; i < text.size(); ++i) {
    const auto byte = static_cast<unsigned char>(text[i]);
    const bool startsEscape = byte == '%' && i + 2 < text.size() && IsHexDigit(text[i + 1]) &&
                              IsHexDigit(text[i + 2]);
    const bool isDropped = byte < 0x20 || (byte == ' ' && i + 1 == text.size());
    if (startsEscape || isDropped) {
      result += {'%', kHexDigits[byte >> 4], kHexDigits[byte & 0xF]};
    } else {
      result += text[i];
    }
  }
  return result;
}

std::string_view StripUrlWhitespace(std::string_view url, std::string& storage) {
  storage.clear();
  const auto isKept = [](char c) { return c == '\0' || static_cast<unsigned char>(c) > 0x20; };
  const auto first = std::find_if(url.begin(), url.end(), isKept);
  if (first == url.end()) {
    return {};
  }
  const auto last = std::find_if(url.rbegin(), url.rend(), isKept).base();

  const std::string_view trimmed =
      url.substr(static_cast<size_t>(first - url.begin()), static_cast<size_t>(last - first));
  constexpr std::string_view kTabOrNewline = "\t\n\r";
  if (trimmed.starts_with("data:") ||
      trimmed.find_first_of(kTabOrNewline) == std::string_view::npos) {
    return trimmed;
  }

  storage.reserve(trimmed.size());
  for (const char c : trimmed) {
    if (kTabOrNewline.find(c) == std::string_view::npos) {
      storage += c;
    }
  }
  return storage;
}

RcString StripUrlWhitespace(const RcString& url) {
  const std::string_view authored(url);
  std::string storage;
  const std::string_view stripped = StripUrlWhitespace(authored, storage);
  if (stripped.empty() || !storage.empty()) {
    return RcString(stripped);
  }
  return url.substr(static_cast<size_t>(stripped.data() - authored.data()), stripped.size());
}

}  // namespace donner
