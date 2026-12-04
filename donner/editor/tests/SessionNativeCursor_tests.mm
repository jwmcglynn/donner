#import <Cocoa/Cocoa.h>
#include <gtest/gtest.h>

#include "donner/editor/NativeWindowChrome.h"

namespace donner::editor {
TEST(SessionNativeCursorTest, CapturesTheInstalledIBeamWithItsNativeHotspot) {
  [NSApplication sharedApplication];
  NSCursor* beam = NSCursor.IBeamCursor;
  [beam push];
  const auto id = CurrentNativeCursorIdentity();
  const auto art = ReadCurrentNativeCursorArtwork(2);
  [NSCursor pop];
  EXPECT_EQ(id, reinterpret_cast<std::uintptr_t>((__bridge void*)beam));
  ASSERT_TRUE(art);
  EXPECT_EQ(art->width, beam.image.size.width);
  EXPECT_EQ(art->height, beam.image.size.height);
  EXPECT_EQ(art->hotspotX, beam.hotSpot.x);
  EXPECT_EQ(art->hotspotY, beam.hotSpot.y);
  EXPECT_NE(art->svg.find("<path"), std::string::npos);
  EXPECT_EQ(art->svg.find("<image"), std::string::npos);
  [NSCursor.arrowCursor push];
  const auto arrow = ReadCurrentNativeCursorArtwork(2);
  [NSCursor pop];
  ASSERT_TRUE(arrow);
  EXPECT_NE(art->svg, arrow->svg);
}
}  // namespace donner::editor
