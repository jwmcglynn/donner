#include "donner/editor/ExternalUrlLauncher.h"

#include <cstdlib>
#include <cstring>
#include <string>

#if defined(__EMSCRIPTEN__)
#include <emscripten.h>
#include <emscripten/threading.h>
#elif defined(__linux__)
#include <spawn.h>
#include <sys/wait.h>

#include <cerrno>

extern char** environ;
#endif

namespace donner::editor {

namespace {

bool LaunchWebUrl(std::string_view url, [[maybe_unused]] bool allowSameTab) {
  if (url.empty()) {
    return false;
  }

#if defined(__EMSCRIPTEN__)
  // The main-thread callback owns the URL until it has copied it into JavaScript.
  const std::string ownedUrl(url);
  char* transfer = ::strdup(ownedUrl.c_str());
  if (!transfer) {
    return false;
  }
  // clang-format off
  MAIN_THREAD_ASYNC_EM_ASM(
      {
        const url = UTF8ToString($0, $1);
        _free($0);
        const opened = window.open(url, '_blank', 'noopener');
        if (!opened && $2) {
          window.location.assign(url);
        }
      },
      transfer, static_cast<int>(url.size()), allowSameTab);
  // clang-format on
  return true;
#elif defined(__linux__)
  std::string program = "xdg-open";
  std::string ownedUrl(url);
  char* arguments[] = {program.data(), ownedUrl.data(), nullptr};
  pid_t child = 0;
  if (posix_spawnp(&child, program.c_str(), nullptr, nullptr, arguments, environ) != 0) {
    return false;
  }

  int status = 0;
  pid_t waitResult = 0;
  do {
    waitResult = waitpid(child, &status, 0);
  } while (waitResult == -1 && errno == EINTR);
  return waitResult == child && WIFEXITED(status) && WEXITSTATUS(status) == 0;
#else
  return false;
#endif
}

}  // namespace

bool LaunchExternalUrl(ExternalUrlTarget target) {
  return LaunchWebUrl(ExternalUrlValue(target), /*allowSameTab=*/true);
}

bool LaunchPreviewWebUrl(std::string_view url) {
  return IsPreviewWebUrl(url) && LaunchWebUrl(url, /*allowSameTab=*/false);
}

}  // namespace donner::editor
