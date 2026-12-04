#include <algorithm>

#include "donner/editor/ExternalUrlLauncher.h"

namespace donner::editor {

std::string_view ExternalUrlValue(ExternalUrlTarget target) {
  switch (target) {
    case ExternalUrlTarget::DonnerRepository: return "https://github.com/jwmcglynn/donner";
  }

  return {};
}

bool IsPreviewWebUrl(std::string_view url) {
  constexpr std::string_view kHttps = "https://";
  constexpr std::string_view kHttp = "http://";
  if (url.size() > 4096 || (!url.starts_with(kHttps) && !url.starts_with(kHttp)) ||
      std::ranges::any_of(
          url, [](unsigned char ch) { return ch <= 0x20 || ch == 0x7f || ch == '\\'; })) {
    return false;
  }
  const std::string_view rest = url.substr(url.starts_with(kHttps) ? kHttps.size() : kHttp.size());
  const std::string_view authority = rest.substr(0, rest.find_first_of("/?#"));
  return !authority.empty() && authority.find('@') == std::string_view::npos &&
         authority.find('%') == std::string_view::npos;
}

}  // namespace donner::editor
