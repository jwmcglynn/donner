#include "donner/editor/ToolDescriptor.h"

#include <gmock/gmock.h>
#include <gtest/gtest.h>

#include <array>
#include <optional>
#include <sstream>
#include <string_view>
#include <vector>

namespace donner::editor {
namespace {

using ::testing::ElementsAre;
using ::testing::Eq;
using ::testing::Field;
using ::testing::Optional;

constexpr std::array<ToolId, 9> kAllTools = {
    ToolId::Select, ToolId::DirectSelect, ToolId::Pen,     ToolId::Text, ToolId::Eyedropper,
    ToolId::Bone,   ToolId::Rectangle,    ToolId::Ellipse, ToolId::Line,
};

constexpr std::array<ToolbarSlot, 6> kAllSlots = {
    ToolbarSlot::Selection, ToolbarSlot::Pen,        ToolbarSlot::Text,
    ToolbarSlot::Shape,     ToolbarSlot::Eyedropper, ToolbarSlot::Bone,
};

std::vector<ToolId> ToolsInSlot(ToolbarSlot slot) {
  std::vector<ToolId> tools;
  for (const ToolDescriptor& descriptor : kToolDescriptors) {
    if (descriptor.slot == slot) {
      tools.push_back(descriptor.id);
    }
  }
  return tools;
}

TEST(ToolDescriptor, EveryToolIdHasItsOwnDescriptor) {
  ASSERT_EQ(kAllTools.size(), kToolCount);
  for (ToolId tool : kAllTools) {
    SCOPED_TRACE(testing::PrintToString(tool));
    EXPECT_EQ(DescriptorForTool(tool).id, tool);
    EXPECT_THAT(DescriptorForTool(tool).displayName, testing::Not(testing::IsEmpty()));
  }
}

// Each tool keeps the name and single-key binding design-tool users expect; the toolbar tooltips
// ("<name> (<key>)") and the shortcut handler both read them. Shortcut range and uniqueness are
// enforced at compile time in ToolDescriptor.h.
TEST(ToolDescriptor, NamesAndShortcutsArePinned) {
  std::vector<std::string_view> names;
  std::vector<char> shortcuts;
  for (const ToolDescriptor& descriptor : kToolDescriptors) {
    names.push_back(descriptor.displayName);
    shortcuts.push_back(descriptor.shortcut);
  }
  EXPECT_THAT(names, ElementsAre("Selection", "X-ray Selection", "Pen", "Type", "Eyedropper",
                                 "Bone", "Rectangle", "Ellipse", "Line"));
  EXPECT_THAT(shortcuts, ElementsAre('V', 'A', 'P', 'T', 'I', 'B', 'M', 'L', '\\'));
}

TEST(ToolDescriptor, ShortcutKeysAreLettersOrListedPunctuation) {
  EXPECT_TRUE(IsSupportedToolShortcut('A'));
  EXPECT_TRUE(IsSupportedToolShortcut('Z'));
  EXPECT_TRUE(IsSupportedToolShortcut('\\'));
  EXPECT_FALSE(IsSupportedToolShortcut('a')) << "shortcuts are uppercase";
  EXPECT_FALSE(IsSupportedToolShortcut('/'));
  EXPECT_FALSE(IsSupportedToolShortcut('\0'));
}

TEST(ToolDescriptor, SlotMembershipMatchesThePalette) {
  EXPECT_THAT(ToolsInSlot(ToolbarSlot::Selection),
              ElementsAre(ToolId::Select, ToolId::DirectSelect));
  EXPECT_THAT(ToolsInSlot(ToolbarSlot::Pen), ElementsAre(ToolId::Pen));
  EXPECT_THAT(ToolsInSlot(ToolbarSlot::Text), ElementsAre(ToolId::Text));
  EXPECT_THAT(ToolsInSlot(ToolbarSlot::Shape),
              ElementsAre(ToolId::Rectangle, ToolId::Ellipse, ToolId::Line));
  EXPECT_THAT(ToolsInSlot(ToolbarSlot::Eyedropper), ElementsAre(ToolId::Eyedropper));
  EXPECT_THAT(ToolsInSlot(ToolbarSlot::Bone), ElementsAre(ToolId::Bone));
  for (ToolbarSlot slot : kAllSlots) {
    EXPECT_EQ(ToolCountInSlot(slot), ToolsInSlot(slot).size());
    EXPECT_EQ(PrimaryToolForSlot(slot), ToolsInSlot(slot).front());
  }
  EXPECT_THAT(kToolbarTools, ElementsAre(ToolId::Select, ToolId::Pen, ToolId::Text,
                                         ToolId::Rectangle, ToolId::Eyedropper, ToolId::Bone));
}

TEST(ToolDescriptor, OnlySlotsWithSeveralToolsHaveAFlyout) {
  ASSERT_EQ(kAllSlots.size(), kToolbarSlotCount);
  for (ToolbarSlot slot : kAllSlots) {
    EXPECT_EQ(DescriptorForSlot(slot).slot, slot);
    EXPECT_EQ(SlotHasFlyout(slot), ToolsInSlot(slot).size() > 1u) << slot;
  }
  EXPECT_TRUE(SlotHasFlyout(ToolbarSlot::Selection));
  EXPECT_EQ(DescriptorForSlot(ToolbarSlot::Selection).flyoutPopup, "Selection tools");
  EXPECT_TRUE(SlotHasFlyout(ToolbarSlot::Shape));
  EXPECT_EQ(DescriptorForSlot(ToolbarSlot::Shape).flyoutPopup, "Shape tools");
}

// ImGui ids of the palette buttons; UI tests and recorded sessions address the buttons by them.
TEST(ToolDescriptor, PaletteButtonIdsAreStable) {
  std::vector<std::string_view> ids;
  for (const ToolbarSlotDescriptor& slot : kToolbarSlots) {
    ids.push_back(slot.buttonId);
  }
  EXPECT_THAT(ids, ElementsAre("##select_tool", "##pen_tool", "##text_tool", "##shape_tool",
                               "##eyedropper_tool", "##bone_tool"));
}

// Saved .rnr replays and the editor-control MCP surface store these names, so the existing ones
// stay byte-identical; new tools only append.
TEST(ToolDescriptor, ReplayToolNamesAreByteIdenticalToSavedReplays) {
  EXPECT_THAT(ReplayToolNames(),
              ElementsAre("select", "pen", "text", "rectangle", "ellipse", "line"));
  EXPECT_THAT(ToolIdForReplayName("select"), Optional(ToolId::Select));
  EXPECT_THAT(ToolIdForReplayName("pen"), Optional(ToolId::Pen));
  EXPECT_THAT(ToolIdForReplayName("text"), Optional(ToolId::Text));
  EXPECT_THAT(ToolIdForReplayName("rectangle"), Optional(ToolId::Rectangle));
  EXPECT_THAT(ToolIdForReplayName("ellipse"), Optional(ToolId::Ellipse));
  EXPECT_THAT(ToolIdForReplayName("line"), Optional(ToolId::Line));
  EXPECT_EQ(ToolIdForReplayName(""), std::nullopt);
  EXPECT_EQ(ToolIdForReplayName("Select"), std::nullopt);
  EXPECT_EQ(ToolIdForReplayName("eyedropper"), std::nullopt);
  EXPECT_EQ(ToolIdForReplayName("direct_select"), std::nullopt);
}

/// Matches a descriptor row's icon, fixed cursor and tooltip hint.
testing::Matcher<const ToolDescriptor&> RowWith(ToolbarIcon icon,
                                                std::optional<EditorCursor> defaultCursor,
                                                std::string_view tooltipHint = "") {
  return testing::AllOf(Field(&ToolDescriptor::icon, icon),
                        Field(&ToolDescriptor::defaultCursor, Eq(defaultCursor)),
                        Field(&ToolDescriptor::tooltipHint, Eq(tooltipHint)));
}

TEST(ToolDescriptor, DescriptorsPinIconsCursorsAndTooltips) {
  EXPECT_THAT(
      kToolDescriptors,
      ElementsAre(
          RowWith(ToolbarIcon::Select, EditorCursor::Select,
                  " - Hold or click the corner for selection tools"),
          RowWith(ToolbarIcon::DirectSelect, EditorCursor::DirectSelect,
                  " - Hold over artwork to pick an object underneath"),
          RowWith(ToolbarIcon::Pen, std::nullopt), RowWith(ToolbarIcon::Text, EditorCursor::Text),
          RowWith(ToolbarIcon::Eyedropper, std::nullopt), RowWith(ToolbarIcon::Bone, std::nullopt),
          // The shape tools' crosshair comes from Tool::hoverCursor.
          RowWith(ToolbarIcon::Rectangle, std::nullopt),
          RowWith(ToolbarIcon::Ellipse, std::nullopt), RowWith(ToolbarIcon::Line, std::nullopt)));
}

TEST(ToolDescriptor, IdentitiesPrintQualifiedNames) {
  std::ostringstream out;
  out << ToolId::DirectSelect << ' ' << ToolbarSlot::Eyedropper << ' ' << ToolId::Line << ' '
      << ToolbarSlot::Shape;
  EXPECT_EQ(out.str(),
            "ToolId::DirectSelect ToolbarSlot::Eyedropper ToolId::Line ToolbarSlot::Shape");
}

TEST(ToolDescriptor, EveryToolbarIconBelongsToExactlyOneTool) {
  std::vector<ToolbarIcon> icons;
  for (const ToolDescriptor& descriptor : kToolDescriptors) {
    icons.push_back(descriptor.icon);
  }
  EXPECT_THAT(icons, testing::UnorderedElementsAreArray(kToolbarIcons));
}

}  // namespace
}  // namespace donner::editor
