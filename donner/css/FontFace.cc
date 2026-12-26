#include "donner/css/FontFace.h"

#include <algorithm>
#include <array>
#include <cassert>
#include <charconv>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <string>
#include <string_view>
#include <variant>
#include <vector>

#include "donner/base/StringUtils.h"

namespace donner::css {

FontFaceDescriptor IdentifyFontFaceDescriptor(std::string_view name) {
  using D = FontFaceDescriptor;
  static constexpr std::pair<std::string_view, D> kDescriptors[] = {
      {"font-family", D::Family},         {"src", D::Source},          {"font-weight", D::Weight},
      {"font-width", D::Width},           {"font-stretch", D::Width},  {"font-style", D::Style},
      {"unicode-range", D::UnicodeRange}, {"font-display", D::Display}};
  for (const auto& [key, descriptor] : kDescriptors) {
    if (StringUtils::EqualsLowercase(name, key)) {
      return descriptor;
    }
  }
  return D::Unknown;
}

namespace {

/// Append a length-prefixed field, so a delimiter inside @p value cannot be read as a field
/// boundary and let two different declarations produce one key.
void appendField(std::string& key, std::string_view value) {
  key += std::to_string(value.size());
  key += ':';
  key += value;
}

/// Round-trip finite percentages without locale-dependent formatting or precision loss.
void AppendPercentageField(std::string& key, double percentage) {
  std::array<char, 64> buffer{};
  const auto result = std::to_chars(buffer.data(), buffer.data() + buffer.size(), percentage);
  assert(result.ec == std::errc{} && "Finite percentage fits the formatting buffer");
  appendField(key, std::string_view(buffer.data(), result.ptr - buffer.data()));
}

/// Append a field holding the raw bytes of a pointer value.
void appendPointerField(std::string& key, const void* pointer) {
  // Formatted as a number rather than raw bytes so the key stays printable, and length-prefixed
  // like every other field so its width cannot shift the following fields.
  appendField(key, std::to_string(reinterpret_cast<uintptr_t>(pointer)));
}

}  // namespace

double FontFace::FontStretchPercentage(int stretch) {
  constexpr std::array<double, 9> kWidths = {50, 62.5, 75, 87.5, 100, 112.5, 125, 150, 200};
  return kWidths[std::clamp(stretch, 1, 9) - 1];
}

std::pair<double, double> FontFace::normalizedFontStretchRange() const {
  if (fontStretchPercentRange) {
    const auto [first, last] = *fontStretchPercentRange;
    if (std::isfinite(first) && std::isfinite(last) && first >= 0 && last >= 0) {
      const double minimum = std::min(first, last);
      const double maximum = std::max(first, last);
      return {minimum == 0 ? 0.0 : minimum, maximum == 0 ? 0.0 : maximum};
    }
  }
  const double width = FontStretchPercentage(fontStretch);
  return {width, width};
}

std::pair<int, int> FontFace::normalizedFontWeightRange() const {
  const int first = std::clamp(fontWeight, 1, 1000);
  const int last = std::clamp(fontWeightMaximum.value_or(fontWeight), 1, 1000);
  return first <= last ? std::pair{first, last} : std::pair{last, first};
}

bool FontFace::coversCodepoint(uint32_t codepoint) const {
  if (unicodeRange.empty()) {
    return true;
  }
  for (const UnicodeRange& range : unicodeRange) {
    if (range.contains(codepoint)) {
      return true;
    }
  }
  return false;
}

std::string FontFaceIdentityKey(const FontFace& face) {
  std::string key;
  appendField(key, StringUtils::ToLowerAscii(std::string_view(face.familyName)));
  const auto [minimumWeight, maximumWeight] = face.normalizedFontWeightRange();
  appendField(key, std::to_string(minimumWeight));
  appendField(key, std::to_string(maximumWeight));
  appendField(key, std::to_string(face.fontStyle));
  const auto [minimumWidth, maximumWidth] = face.normalizedFontStretchRange();
  AppendPercentageField(key, minimumWidth);
  AppendPercentageField(key, maximumWidth);
  appendField(key, face.fontWeightDeclared ? "W" : "-");
  appendField(key, face.fontStretchDeclared ? "S" : "-");
  appendField(key, std::to_string(static_cast<int>(face.fontDisplay)));
  appendField(key, std::to_string(face.unicodeRange.size()));
  for (const UnicodeRange& range : face.unicodeRange) {
    appendField(key, std::to_string(range.start));
    appendField(key, std::to_string(range.end));
  }
  appendField(key, std::to_string(face.sources.size()));

  for (const FontFaceSource& source : face.sources) {
    appendField(key, std::to_string(static_cast<int>(source.kind)));
    appendField(key, source.trusted ? "T" : "U");
    appendField(key, std::string_view(source.formatHint));
    appendField(key, std::to_string(source.techHints.size()));
    for (const RcString& tech : source.techHints) {
      appendField(key, std::string_view(tech));
    }

    // Which alternative of the payload variant is held, tagged separately from its value so a
    // string payload can never read as a payload of another shape. These name the variant
    // alternative, not `FontFaceSource::Kind`; the kind is a separate field above, and a malformed
    // source can pair any kind with either alternative.
    if (const auto* text = std::get_if<RcString>(&source.payload)) {
      appendField(key, "payload-string");
      appendField(key, std::string_view(*text));
    } else if (const auto* data =
                   std::get_if<std::shared_ptr<const std::vector<uint8_t>>>(&source.payload)) {
      // Payload identity, not payload contents: hashing every byte would cost more than the load
      // this key exists to avoid, and the buffers are immutable and shared.
      appendField(key, "payload-bytes");
      appendPointerField(key, data->get());
    } else {
      // No alternative matched, which means the payload variant gained a case this key does not
      // know how to distinguish. Tag it so it cannot collapse onto one that is known.
      appendField(key, "payload-unknown");
    }
  }

  return key;
}

}  // namespace donner::css
