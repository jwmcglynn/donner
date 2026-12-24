#pragma once
/// @file

#include <cstdint>
#include <string>
#include <string_view>
#include <vector>

#include "donner/base/RcString.h"
#include "donner/base/Utils.h"

namespace donner {

/**
 * Decode a URL-encoded string into a byte array, translating `%XX` sequences into the corresponding
 * byte value.
 *
 * @see https://url.spec.whatwg.org/#percent-encoded-bytes
 *
 * @param urlEncodedString The URL-encoded string to decode.
 * @return A vector of decoded byte values.
 */
std::vector<uint8_t> UrlDecode(std::string_view urlEncodedString);

/**
 * Percent-encode the parts of \p text that would change when it is written as the fragment of a URL
 * and read back with \ref StripUrlWhitespace and \ref UrlDecode: a `%` before two hexadecimal
 * digits, control characters, and a space at the end.
 *
 * @param text Decoded fragment, without a leading `#`.
 * @return The fragment to write. It equals \p text if nothing needs encoding.
 */
std::string EncodeUrlFragment(std::string_view text);

/// Whether the URL parser drops \p c at the ends of a URL. False for NUL, see
/// \ref StripUrlWhitespace.
constexpr bool IsStrippedAtUrlEnds(char c) {
  return c != '\0' && static_cast<unsigned char>(c) <= 0x20;
}

/**
 * Remove the characters that the URL parser drops before it reads a URL: control characters and
 * spaces at both ends, and tabs and newlines anywhere.
 *
 * Two inputs are kept so that later checks still see them: a NUL is never removed, and the payload
 * of a `data:` URL keeps its tabs and newlines.
 *
 * @see https://url.spec.whatwg.org/#concept-basic-url-parser
 *
 * @param url The URL as authored.
 * @return The URL to classify, load or look up. Applying the function again changes nothing.
 */
RcString StripUrlWhitespace(const RcString& url);

/**
 * Like \ref StripUrlWhitespace, without copying a URL that has nothing to remove inside.
 *
 * @param url The URL as authored.
 * @param storage Holds the result if characters inside \p url were removed, and is empty otherwise.
 * @return The URL without the removed characters, as a view of \p url or of all of \p storage.
 */
std::string_view StripUrlWhitespace(std::string_view url UTILS_LIFETIME_BOUND,
                                    std::string& storage UTILS_LIFETIME_BOUND);

}  // namespace donner
