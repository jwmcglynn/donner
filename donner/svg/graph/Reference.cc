#include "donner/svg/graph/Reference.h"

#include "donner/base/Utf8.h"
#include "donner/base/encoding/UrlDecode.h"
#include "donner/svg/components/AttachedIdLookup.h"
#include "donner/svg/components/ElementTypeComponent.h"

namespace donner::svg {

namespace {

constexpr std::string_view kDataScheme = "data:";

/// Find the fragment delimiter of \p url, or npos if it has none. This is the only place that
/// splits a URL. Every '#' in a `data:` URL is data.
size_t FindFragmentDelimiter(std::string_view url) {
  return url.starts_with(kDataScheme) ? std::string_view::npos : url.find('#');
}

std::optional<ResolvedReference> ResolveAttachedFragment(Registry& registry,
                                                         const RcString& fragment) {
  const Entity entity = components::FindAttachedEntityByFragment(registry, fragment);
  if (entity == entt::null || !components::HasSvgNamespace(registry, entity)) {
    return std::nullopt;
  }

  return ResolvedReference{EntityHandle(registry, entity)};
}

}  // namespace

RcString Reference::UrlForId(std::string_view id) {
  return RcString("#" + EncodeUrlFragment(id));
}

RcString Reference::url() const {
  return StripUrlWhitespace(href);
}

bool Reference::isExternal() const {
  const RcString stripped = url();
  const std::string_view view(stripped);

  // Data URLs are inline content, not external document references.
  return !view.empty() && !view.starts_with('#') && !view.starts_with(kDataScheme);
}

bool Reference::hasSafeRepresentation() const {
  const std::string_view value(href);
  return value.size() <= kMaximumHrefBytes && value.find('\0') == std::string_view::npos &&
         Utf8::IsValidString(value);
}

RcString Reference::documentUrl() const {
  if (!isExternal()) {
    return RcString();
  }

  const RcString stripped = url();
  const size_t hashPos = FindFragmentDelimiter(stripped);
  return hashPos == std::string_view::npos ? stripped : stripped.substr(0, hashPos);
}

RcString Reference::fragment() const {
  const RcString stripped = url();
  const size_t hashPos = FindFragmentDelimiter(stripped);
  return hashPos == std::string_view::npos ? RcString() : stripped.substr(hashPos + 1);
}

RcString Reference::decodedFragment() const {
  return hasSafeRepresentation() ? components::DecodeFragmentId(fragment()) : RcString();
}

RcString Reference::sameDocumentId() const {
  return isExternal() ? RcString() : decodedFragment();
}

std::optional<ResolvedReference> Reference::resolve(Registry& registry) const {
  return isExternal() ? std::nullopt : resolveFragment(registry);
}

std::optional<ResolvedReference> Reference::resolveFragment(Registry& registry) const {
  if (!hasSafeRepresentation()) {
    return std::nullopt;
  }
  const RcString id = fragment();
  if (id.empty()) {
    return std::nullopt;
  }

  return ResolveAttachedFragment(registry, id);
}

}  // namespace donner::svg
