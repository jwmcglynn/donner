#include "donner/editor/ExternalUrlLauncher.h"

#import <AppKit/AppKit.h>

#include <string>

namespace donner::editor {

namespace {

bool LaunchWebUrl(const std::string& url) {
  if (url.empty()) {
    return false;
  }

  @autoreleasepool {
    NSString* value = [NSString stringWithUTF8String:url.c_str()];
    if (value == nil) {
      return false;
    }

    NSURL* externalUrl = [NSURL URLWithString:value];
    return externalUrl != nil && [[NSWorkspace sharedWorkspace] openURL:externalUrl];
  }
}

}  // namespace

bool LaunchExternalUrl(ExternalUrlTarget target) {
  return LaunchWebUrl(std::string(ExternalUrlValue(target)));
}

bool LaunchPreviewWebUrl(std::string_view url) {
  return IsPreviewWebUrl(url) && LaunchWebUrl(std::string(url));
}

}  // namespace donner::editor
