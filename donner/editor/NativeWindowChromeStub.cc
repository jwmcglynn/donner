#include "donner/editor/NativeWindowChrome.h"

// Non-macOS fallback: no native title-bar chrome. The edited state is shown
// in the title text instead (see ComposeWindowTitle's showEditedDotInText).

namespace donner::editor {

std::uintptr_t CurrentNativeCursorIdentity() {
  return 0;
}

std::optional<NativeCursorArtwork> ReadCurrentNativeCursorArtwork(double) {
  return std::nullopt;
}

bool NativeWindowChromeAvailable() {
  return false;
}

void ApplyNativeWindowChrome(GLFWwindow* window, const WindowChromeState& state) {
  (void)window;
  (void)state;
}

}  // namespace donner::editor
