#include "donner/svg/graph/Reference.h"

#include <cstdint>
#include <vector>

#include "donner/base/Utf8.h"
#include "donner/base/encoding/UrlDecode.h"
#include "donner/svg/components/AttachedIdLookup.h"
#include "donner/svg/components/ElementTypeComponent.h"

namespace donner::svg {

namespace {

/// Find the position of the '#' fragment delimiter in an href string.
/// Returns std::string_view::npos if there is no fragment.
size_t findFragmentDelimiter(std::string_view href) {
  // Data URLs may contain '#' in the encoded data, so skip past "data:" prefix.
  if (StringUtils::StartsWith(href, std::string_view("data:"))) {
    return std::string_view::npos;
  }

  return href.find('#');
}

std::optional<ResolvedReference> ResolveAttachedEntityById(Registry& registry, const RcString& id) {
  const Entity entity = components::FindAttachedEntityById(registry, id);
  if (entity == entt::null || !components::HasSvgNamespace(registry, entity)) {
    return std::nullopt;
  }

  return ResolvedReference{EntityHandle(registry, entity)};
}

}  // namespace

bool Reference::isExternal() const {
  const std::string_view sv(href);
  if (sv.empty()) {
    return false;
  }

  // A same-document reference starts with '#'.
  if (sv[0] == '#') {
    return false;
  }

  // Data URLs are not external document references.
  if (StringUtils::StartsWith(sv, std::string_view("data:"))) {
    return false;
  }

  return true;
}

bool Reference::hasSafeRepresentation() const {
  const std::string_view value(href);
  return value.size() <= kMaximumHrefBytes && value.find('\0') == std::string_view::npos &&
         Utf8::IsValidString(value);
}

std::string_view Reference::documentUrl() const {
  const std::string_view sv(href);
  if (sv.empty() || sv[0] == '#') {
    return {};
  }

  // Data URLs are inline content, not external document references.
  if (StringUtils::StartsWith(sv, std::string_view("data:"))) {
    return {};
  }

  const size_t hashPos = findFragmentDelimiter(sv);
  if (hashPos == std::string_view::npos) {
    return sv;
  }

  return sv.substr(0, hashPos);
}

std::string_view Reference::fragment() const {
  const std::string_view sv(href);
  if (sv.empty()) {
    return {};
  }

  // Same-document reference: "#id" → fragment is "id".
  if (sv[0] == '#') {
    return sv.substr(1);
  }

  // External reference: "file.svg#id" → fragment is "id".
  const size_t hashPos = findFragmentDelimiter(sv);
  if (hashPos == std::string_view::npos || hashPos + 1 >= sv.size()) {
    return {};
  }

  return sv.substr(hashPos + 1);
}

RcString Reference::decodedFragment() const {
  if (!hasSafeRepresentation()) {
    return RcString();
  }
  const std::vector<uint8_t> bytes = UrlDecode(fragment());
  const std::string_view decoded(reinterpret_cast<const char*>(bytes.data()),  // NOLINT: bytes
                                 bytes.size());
  if (decoded.find('\0') != std::string_view::npos || !Utf8::IsValidString(decoded)) {
    return RcString();
  }
  return RcString(decoded);
}

std::optional<ResolvedReference> Reference::resolve(Registry& registry) const {
  if (!hasSafeRepresentation()) {
    return std::nullopt;
  }
  if (StringUtils::StartsWith(href, std::string_view("#"))) {
    return ResolveAttachedEntityById(registry, href.substr(1));
  }

  return std::nullopt;
}

std::optional<ResolvedReference> Reference::resolveFragment(Registry& registry) const {
  if (!hasSafeRepresentation()) {
    return std::nullopt;
  }
  const std::string_view frag = fragment();
  if (frag.empty()) {
    return std::nullopt;
  }

  return ResolveAttachedEntityById(registry, RcString(frag));
}

}  // namespace donner::svg
