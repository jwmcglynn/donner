#pragma once
/// @file

#include <cstdint>
#include <string_view>
#include <vector>

#include "donner/base/RcString.h"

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

}  // namespace donner
