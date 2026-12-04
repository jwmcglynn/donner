#include "donner/editor/NativeWindowChrome.h"

#import <Cocoa/Cocoa.h>

#include <cmath>
#include <filesystem>
#include <format>
#include <map>
#include <system_error>
#include <vector>

#define GLFW_EXPOSE_NATIVE_COCOA
extern "C" {
#include "GLFW/glfw3.h"
#include "GLFW/glfw3native.h"
}

namespace donner::editor {

namespace {

std::string CursorPaths(const std::vector<uint32_t>& pixels, int width, int height) {
  std::map<uint32_t, std::string> paths;
  for (int y = 0; y < height; ++y) {
    for (int x = 0; x < width;) {
      const int start = x;
      const uint32_t color = pixels[y * width + x++];
      while (x < width && pixels[y * width + x] == color) {
        ++x;
      }
      if ((color >> 24) != 0) {
        paths[color] += std::format("M{} {}h{}v1h-{}Z", start, y, x - start, x - start);
      }
    }
  }
  std::string result;
  for (const auto& [color, path] : paths) {
    const auto alpha = color >> 24;
    const auto straight = [&](int shift) {
      return std::min(255u, (((color >> shift) & 255u) * 255 + alpha / 2) / alpha);
    };
    result += std::format("<path fill=\"#{:02x}{:02x}{:02x}{:02x}\" d=\"{}\"/>", straight(0),
                          straight(8), straight(16), alpha, path);
  }
  return result;
}

}  // namespace

std::uintptr_t CurrentNativeCursorIdentity() {
  return reinterpret_cast<std::uintptr_t>((__bridge void*)NSCursor.currentCursor);
}

std::optional<NativeCursorArtwork> ReadCurrentNativeCursorArtwork(double scale) {
  NSCursor* cursor = NSCursor.currentCursor;
  NSImage* image = cursor.image;
  const NSSize size = image.size;
  const int width = static_cast<int>(std::ceil(size.width * scale));
  const int height = static_cast<int>(std::ceil(size.height * scale));
  if (width <= 0 || height <= 0 || width > 512 || height > 512) {
    return std::nullopt;
  }
  std::vector<uint32_t> pixels(static_cast<size_t>(width) * height);
  CGColorSpaceRef space = CGColorSpaceCreateWithName(kCGColorSpaceSRGB);
  CGContextRef bitmap = CGBitmapContextCreate(
      pixels.data(), width, height, 8, width * 4, space,
      kCGImageAlphaPremultipliedLast | static_cast<uint32_t>(kCGBitmapByteOrder32Big));
  CGColorSpaceRelease(space);
  if (!bitmap) {
    return std::nullopt;
  }
  [NSGraphicsContext saveGraphicsState];
  NSGraphicsContext.currentContext = [NSGraphicsContext graphicsContextWithCGContext:bitmap
                                                                             flipped:NO];
  CGContextScaleCTM(bitmap, width / size.width, height / size.height);
  [image drawInRect:NSMakeRect(0, 0, size.width, size.height)
           fromRect:NSZeroRect
          operation:NSCompositingOperationCopy
           fraction:1.0];
  [NSGraphicsContext restoreGraphicsState];
  CGContextRelease(bitmap);
  const std::string svg =
      std::format("<svg xmlns=\"http://www.w3.org/2000/svg\" viewBox=\"0 0 {} {}\">{}</svg>", width,
                  height, CursorPaths(pixels, width, height));
  return NativeCursorArtwork{svg, cursor.hotSpot.x, cursor.hotSpot.y, size.width, size.height};
}

bool NativeWindowChromeAvailable() {
  return true;
}

void ApplyNativeWindowChrome(GLFWwindow* window, const WindowChromeState& state) {
  if (window == nullptr) {
    return;
  }
  NSWindow* cocoaWindow = glfwGetCocoaWindow(window);
  if (cocoaWindow == nil) {
    return;
  }

  // The native close-button "dot" reflects unsaved changes.
  cocoaWindow.documentEdited = state.edited ? YES : NO;

  // The proxy icon (draggable title-bar file icon) tracks the open file.
  // Only point it at a file that actually exists on disk; otherwise clear
  // it so an untitled or not-yet-saved buffer shows no proxy.
  NSURL* representedUrl = nil;
  if (state.filePath.has_value() && !state.filePath->empty()) {
    std::error_code ec;
    std::filesystem::path absolute = std::filesystem::absolute(*state.filePath, ec);
    if (!ec && std::filesystem::exists(absolute, ec) && !ec) {
      NSString* pathString = [NSString stringWithUTF8String:absolute.string().c_str()];
      representedUrl = [NSURL fileURLWithPath:pathString];
    }
  }
  cocoaWindow.representedURL = representedUrl;
}

}  // namespace donner::editor
