#pragma once
/// @file

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <optional>
#include <ostream>
#include <utility>

#include "donner/base/SmallVector.h"

namespace donner::svg {

/// One OpenType variation-axis coordinate from `font-variation-settings`.
struct FontVariationAxis {
  uint32_t tag = 0;  ///< Four printable ASCII bytes, in OpenType big-endian order.
  double value = 0;  ///< Design-space coordinate before the font's axis-range clamp.
  /// Derived from `font-weight` or `font-stretch`, so the matched face's descriptors limit it.
  bool automatic = false;

  bool operator==(const FontVariationAxis&) const = default;
};

inline std::ostream& operator<<(std::ostream& os, const FontVariationAxis& axis) {
  return os << "FontVariationAxis(tag=" << axis.tag << ", value=" << axis.value << ")";
}

/// Weight and width ranges that an `@font-face` rule declares, in design-space units.
struct DeclaredAxisRanges {
  std::optional<std::pair<double, double>> weight;  ///< `font-weight` descriptor, if declared.
  std::optional<std::pair<double, double>> width;   ///< `font-width` descriptor, if declared.

  /// Return the coordinate to request from the face. CSS Fonts 4 limits an automatic weight or
  /// width to the declared range; explicit `font-variation-settings` values are not limited.
  [[nodiscard]] double resolve(const FontVariationAxis& axis) const {
    constexpr uint32_t kWeightTag = 0x77676874u;
    const auto& range = axis.tag == kWeightTag ? weight : width;
    return axis.automatic && range ? std::clamp(axis.value, range->first, range->second)
                                   : axis.value;
  }
};

/// Bounded, canonical list of OpenType variation coordinates.
///
/// Computed text runs combine registered axes from higher-level font properties with explicitly
/// authored `font-variation-settings`; explicit coordinates take precedence.
class FontVariationSettings {
public:
  /// Authored values leave room for registered axes derived from higher-level properties.
  static constexpr std::size_t kMaximumExplicitAxes = 28;
  static constexpr std::size_t kMaximumAxes = 32;

  using Storage = SmallVector<FontVariationAxis, 4>;
  using const_iterator = Storage::const_iterator;

  [[nodiscard]] bool empty() const { return axes_.empty(); }
  [[nodiscard]] std::size_t size() const { return axes_.size(); }
  [[nodiscard]] const FontVariationAxis& operator[](std::size_t index) const {
    return axes_[index];
  }
  [[nodiscard]] const_iterator begin() const { return axes_.begin(); }
  [[nodiscard]] const_iterator end() const { return axes_.end(); }
  [[nodiscard]] std::size_t capacity() const { return axes_.capacity(); }
  [[nodiscard]] std::size_t dynamicBytes() const {
    return axes_.capacity() > 4 ? axes_.capacity() * sizeof(FontVariationAxis) : 0;
  }

  /// Return the axis with a tag, or null.
  [[nodiscard]] const FontVariationAxis* find(uint32_t tag) const {
    for (const FontVariationAxis& axis : axes_) {
      if (axis.tag == tag) {
        return &axis;
      }
    }
    return nullptr;
  }

  [[nodiscard]] std::optional<double> value(uint32_t tag) const {
    const FontVariationAxis* axis = find(tag);
    return axis ? std::optional(axis->value) : std::nullopt;
  }

  /// Stable process-independent identity for renderer caches; equality still compares all axes.
  [[nodiscard]] uint64_t digest() const {
    uint64_t result = 1469598103934665603ull;
    for (const FontVariationAxis& axis : axes_) {
      uint64_t bits = 0;
      const double canonicalValue = axis.value == 0.0 ? 0.0 : axis.value;
      std::memcpy(&bits, &canonicalValue, sizeof(bits));
      result = (result ^ axis.tag) * 1099511628211ull;
      result = (result ^ bits) * 1099511628211ull;
    }
    return result;
  }

  /// Insert or replace an axis, preserving ascending tag order and one value per tag.
  /// @return False only when inserting a new axis would exceed the total-axis bound.
  bool set(uint32_t tag, double value, bool automatic = false) {
    auto position = axes_.begin();
    while (position != axes_.end() && position->tag < tag) {
      ++position;
    }
    if (position != axes_.end() && position->tag == tag) {
      *position = FontVariationAxis{tag, value, automatic};
      return true;
    }
    if (axes_.size() >= kMaximumAxes) {
      return false;
    }
    axes_.insert(position, FontVariationAxis{tag, value, automatic});
    return true;
  }

  bool operator==(const FontVariationSettings& other) const {
    return axes_.size() == other.axes_.size() &&
           std::equal(axes_.begin(), axes_.end(), other.axes_.begin());
  }

private:
  Storage axes_;
};

inline std::ostream& operator<<(std::ostream& os, const FontVariationSettings& settings) {
  os << "[";
  for (std::size_t index = 0; index < settings.size(); ++index) {
    if (index != 0) {
      os << ", ";
    }
    os << settings[index];
  }
  return os << "]";
}

}  // namespace donner::svg
