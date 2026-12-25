#include "donner/editor/TextInspectorPanel.h"

#include <gmock/gmock.h>
#include <gtest/gtest.h>

#include <array>
#include <optional>
#include <string>
#include <string_view>

#include "donner/editor/EditorApp.h"
#include "donner/editor/EditorCommand.h"
#include "donner/editor/ImGuiIncludes.h"
#include "donner/svg/DocumentState.h"
#include "donner/svg/SVGTextElement.h"

namespace donner::editor {

namespace internal {

std::string FormatColor(const std::array<float, 4>& color);
std::optional<svg::SVGElement> SingleSelectedText(EditorApp& app);

}  // namespace internal

namespace {

constexpr std::string_view kTextDoc =
    R"(<svg xmlns="http://www.w3.org/2000/svg" width="100" height="100">
         <text id="t" x="10" y="20" font-family="serif" font-size="16">Hello</text>
       </svg>)";

constexpr std::string_view kTextDocWithOnlyStrokeWidth =
    R"(<svg xmlns="http://www.w3.org/2000/svg" width="100" height="100">
         <text id="t" stroke-width="3">Plain</text>
       </svg>)";

class TextInspectorPanelTest : public ::testing::Test {
protected:
  void SetUp() override {
    IMGUI_CHECKVERSION();
    imguiContext_ = ImGui::CreateContext();
    ImGuiIO& io = ImGui::GetIO();
    io.DisplaySize = ImVec2(800, 600);
    io.ConfigMacOSXBehaviors = false;
    io.Fonts->Build();
  }

  void TearDown() override {
    if (imguiContext_ != nullptr) {
      ImGui::DestroyContext(imguiContext_);
      imguiContext_ = nullptr;
    }
  }

  ImGuiContext* imguiContext_ = nullptr;

  static bool RenderPanelFrame(TextInspectorPanel& panel, EditorApp& app, double nowSeconds,
                               const char* windowName) {
    ImGui::NewFrame();
    ImGui::Begin(windowName, nullptr, ImGuiWindowFlags_NoSavedSettings);
    const bool queuedMutation = panel.render(&app, nowSeconds);
    ImGui::End();
    ImGui::Render();
    return queuedMutation;
  }
};

TEST(TextInspectorPanelInternalTest, FormatColorClampsChannelsAndOmitsOpaqueAlpha) {
  EXPECT_EQ(internal::FormatColor({0.0f, 0.5f, 1.0f, 1.0f}), "#0080ff");
  EXPECT_EQ(internal::FormatColor({1.0f, 0.0f, 0.0f, 0.5f}), "#ff000080");
  EXPECT_EQ(internal::FormatColor({2.0f, -1.0f, 0.25f, -0.5f}), "#ff004000");
}

TEST(TextInspectorPanelInternalTest, SingleSelectedTextRequiresExactlyOneTextElement) {
  EditorApp app;
  ASSERT_TRUE(app.loadFromString(
      R"(<svg xmlns="http://www.w3.org/2000/svg" width="100" height="100">
           <text id="text">Label</text>
           <rect id="rect" width="10" height="10"/>
         </svg>)"));

  const std::optional<svg::SVGElement> text = app.document().document().querySelector("#text");
  const std::optional<svg::SVGElement> rect = app.document().document().querySelector("#rect");
  ASSERT_TRUE(text.has_value());
  ASSERT_TRUE(rect.has_value());

  EXPECT_FALSE(internal::SingleSelectedText(app).has_value());

  app.setSelection(*rect);
  EXPECT_FALSE(internal::SingleSelectedText(app).has_value());

  app.setSelection(*text);
  ASSERT_TRUE(internal::SingleSelectedText(app).has_value());
  EXPECT_EQ(*internal::SingleSelectedText(app), *text);

  app.setSelection(std::vector<svg::SVGElement>{*text, *rect});
  EXPECT_FALSE(internal::SingleSelectedText(app).has_value());
}

// Regression for a QA-found SIGABRT: selecting a <text> and opening the Text
// inspector aborted because the panel read `textContent()` /
// attributes (raw ECS access) without a scoped read access, while the live
// editor keeps the document in ThreadingMode::ConcurrentDom. The panel must
// guard those reads. At the parent commit this test aborts inside
// `SVGTextContentElement::textContent()`; with the fix it renders cleanly.
TEST_F(TextInspectorPanelTest, RendersSelectedTextUnderConcurrentDomWithoutCrashing) {
  EditorApp app;
  ASSERT_TRUE(app.loadFromString(std::string(kTextDoc)));

  const std::optional<svg::SVGElement> text = app.document().document().querySelector("#t");
  ASSERT_TRUE(text.has_value());
  app.setSelection(*text);

  // Mirror the live editor: any UI-thread ECS read must hold an access guard
  // once the document is in ConcurrentDom.
  app.document().document().setThreadingMode(svg::ThreadingMode::ConcurrentDom);

  TextInspectorPanel panel;

  ImGui::NewFrame();
  ImGui::Begin("##text_inspector_test", nullptr, ImGuiWindowFlags_NoSavedSettings);
  panel.render(&app, /*nowSeconds=*/0.0);
  ImGui::End();
  ImGui::Render();

  // Reaching here means the access-assert did not abort the process.
  EXPECT_EQ(app.selectedElements().size(), 1u);
}

/// Edits a field of the panel through the keyboard, for the text element of a document.
class TextInspectorPanelEditTest : public TextInspectorPanelTest {
protected:
  /// Distance from the first field of the panel, in the order of keyboard focus.
  enum class Field { Content = 0, FontFamily = 1, FontSize = 2, StrokeWidth };

  static std::string TextSource(std::string_view attributes, std::string_view content) {
    std::string source = R"(<svg xmlns="http://www.w3.org/2000/svg"><text id="t")";
    source.append(attributes).append(">").append(content).append("</text></svg>");
    return source;
  }

  void load(const std::string& source) {
    ASSERT_TRUE(app_.loadFromString(source));
    const std::optional<svg::SVGElement> text = app_.document().document().querySelector("#t");
    ASSERT_THAT(text, testing::Ne(std::nullopt));
    app_.setSelection(*text);
    frame();
  }

  void frame(std::optional<Field> focus = std::nullopt) {
    ImGui::NewFrame();
    ImGui::Begin("##text_inspector_edit", nullptr, ImGuiWindowFlags_NoSavedSettings);
    if (focus.has_value() && *focus != Field::StrokeWidth) {
      ImGui::SetKeyboardFocusHere(static_cast<int>(*focus));
    }
    panel_.render(rendererBusy_ ? nullptr : &app_, nowSeconds_);
    if (focus == Field::StrokeWidth) {
      ImGui::SetKeyboardFocusHere(-1);  // It is the last field.
    }
    ImGui::End();
    ImGui::Render();
  }

  /// Move the keyboard focus to \p field through the fields before it. ImGui counts the distance to
  /// a field from the item that was used last, so a direct jump can end at another field.
  void focusField(Field field) {
    for (int step = 0; step <= static_cast<int>(field); ++step) {
      frame(static_cast<Field>(step));
      frame();
      frame();
    }
  }

  void press(ImGuiKey key) {
    ImGui::GetIO().AddKeyEvent(key, true);
    frame();
    ImGui::GetIO().AddKeyEvent(key, false);
    frame();
  }

  void type(std::string_view text) {
    for (const char character : text) {
      ImGui::GetIO().AddInputCharacter(static_cast<unsigned char>(character));
      frame();
    }
  }

  /// Wait until the panel writes the content, and apply it.
  void commitContent() {
    nowSeconds_ += 2.0 * TextInspectorPanel::kContentCommitIdleSeconds;
    frame();
    app_.flushFrame();
  }

  std::string source() { return std::string(app_.document().document().source()); }

  svg::SVGElement textElement() { return *app_.document().document().querySelector("#t"); }

  std::string elementText() {
    return textElement().cast<svg::SVGTextElement>().textContent().str();
  }

  EditorApp app_;
  TextInspectorPanel panel_;
  double nowSeconds_ = 0.0;
  bool rendererBusy_ = false;  ///< The panel gets no app, as while a frame is being rendered.
};

class TextInspectorPanelContentTest : public TextInspectorPanelEditTest,
                                      public testing::WithParamInterface<std::string> {};

TEST_P(TextInspectorPanelContentTest, DeletingTheFirstCharacterKeepsTheRest) {
  const std::string content = GetParam();
  load(TextSource("", content));

  focusField(Field::Content);
  press(ImGuiKey_Home);
  press(ImGuiKey_Delete);
  commitContent();

  EXPECT_EQ(source(), TextSource("", content.substr(1)));
  EXPECT_EQ(elementText(), content.substr(1));
}

INSTANTIATE_TEST_SUITE_P(Lengths, TextInspectorPanelContentTest,
                         testing::Values("short text", std::string(600, 'a') + " end",
                                         std::string(510, 'a') + "\xC3\xA9 end"),
                         [](const testing::TestParamInfo<std::string>& info) {
                           return "Bytes" + std::to_string(info.param.size());
                         });

TEST_F(TextInspectorPanelEditTest, ContentGrowsWhileTyping) {
  const std::string content(500, 'a');
  const std::string typed = "typed past the size of the text";
  load(TextSource("", content));

  focusField(Field::Content);
  press(ImGuiKey_End);
  type(typed);
  commitContent();

  EXPECT_EQ(source(), TextSource("", content + typed));
  EXPECT_EQ(elementText(), content + typed);
}

TEST_F(TextInspectorPanelEditTest, UndoRestoresLongContent) {
  const std::string content = std::string(600, 'a') + " end";
  load(TextSource("", content));

  focusField(Field::Content);
  press(ImGuiKey_End);
  type("!");
  commitContent();
  ASSERT_EQ(source(), TextSource("", content + "!"));

  app_.undo();
  app_.flushFrame();
  EXPECT_EQ(source(), TextSource("", content));
  EXPECT_EQ(elementText(), content);
}

TEST_F(TextInspectorPanelEditTest, EditAfterUndoStartsFromTheRestoredContent) {
  load(TextSource("", "abc"));
  focusField(Field::Content);
  press(ImGuiKey_End);
  type("!");
  commitContent();
  press(ImGuiKey_Enter);
  ASSERT_EQ(elementText(), "abc!");

  app_.undo();
  app_.flushFrame();
  app_.setSelection(textElement());
  frame();
  focusField(Field::Content);
  press(ImGuiKey_End);
  type("?");
  commitContent();
  EXPECT_EQ(source(), TextSource("", "abc?"));
}

// The fields follow the element, so an edit starts from the current value and not from an old one.
TEST_F(TextInspectorPanelEditTest, EditAfterAnotherContentChangeKeepsThatChange) {
  load(TextSource("", "abc"));
  app_.applyMutation(EditorCommand::SetTextContentCommand(textElement(), "changed elsewhere"));
  app_.flushFrame();

  focusField(Field::Content);
  press(ImGuiKey_End);
  type("?");
  commitContent();
  EXPECT_EQ(source(), TextSource("", "changed elsewhere?"));
}

TEST_F(TextInspectorPanelEditTest, EditAfterAnotherAttributeChangeKeepsThatChange) {
  load(TextSource(" font-family=\"1\" font-size=\"1\" stroke-width=\"1\"", "Text"));
  for (const char* name : {"font-family", "font-size", "stroke-width"}) {
    app_.applyMutation(EditorCommand::SetAttributeCommand(textElement(), name, "20"));
  }
  app_.flushFrame();

  for (const Field field : {Field::FontFamily, Field::FontSize, Field::StrokeWidth}) {
    focusField(field);
    press(ImGuiKey_End);
    type("5");
    press(ImGuiKey_Enter);
    app_.flushFrame();
  }
  EXPECT_EQ(source(),
            TextSource(" font-family=\"205\" font-size=\"205\" stroke-width=\"205\"", "Text"));
}

// A field loses the keyboard focus in a frame that does not draw the panel. The text typed before
// is still written.
TEST_F(TextInspectorPanelEditTest, AttributeTypedBeforeABusyFrameIsWritten) {
  load(TextSource(" font-family=\"1\" font-size=\"1\" stroke-width=\"1\"", "Text"));
  for (const Field field : {Field::FontFamily, Field::FontSize, Field::StrokeWidth}) {
    focusField(field);
    press(ImGuiKey_End);
    type("5");
    rendererBusy_ = true;
    frame();
    frame();
    rendererBusy_ = false;
    frame();
    app_.flushFrame();
    frame();
  }
  EXPECT_EQ(source(),
            TextSource(" font-family=\"15\" font-size=\"15\" stroke-width=\"15\"", "Text"));
}

// A change made elsewhere does not replace the text that the user is typing.
TEST_F(TextInspectorPanelEditTest, ChangeElsewhereDoesNotReplaceTextBeingTyped) {
  load(TextSource(" font-size=\"1\"", "abc"));
  focusField(Field::Content);
  press(ImGuiKey_End);
  type("!");
  app_.applyMutation(EditorCommand::SetTextContentCommand(textElement(), "changed elsewhere"));
  app_.flushFrame();
  frame();
  type("?");
  commitContent();
  EXPECT_EQ(elementText(), "abc!?");
  press(ImGuiKey_Enter);

  focusField(Field::FontSize);
  press(ImGuiKey_End);
  type("5");
  app_.applyMutation(EditorCommand::SetAttributeCommand(textElement(), "font-size", "20"));
  app_.flushFrame();
  frame();
  type("6");
  // Moving the focus to an earlier field commits the edit.
  focusField(Field::Content);
  app_.flushFrame();
  EXPECT_EQ(source(), TextSource(" font-size=\"156\"", "abc!?"));
}

TEST_F(TextInspectorPanelEditTest, LongAttributesKeepTheirValueWhenEdited) {
  const std::string family = std::string(300, 'a') + ", serif";
  const std::string number = "16." + std::string(80, '0');
  const auto attributes = [](std::string_view fontFamily, std::string_view fontSize,
                             std::string_view strokeWidth) {
    std::string result = " font-family=\"";
    result.append(fontFamily).append("\" font-size=\"").append(fontSize);
    result.append("\" stroke-width=\"").append(strokeWidth).append("\"");
    return result;
  };
  load(TextSource(attributes(family, number, number), "Text"));

  for (const Field field : {Field::FontFamily, Field::FontSize, Field::StrokeWidth}) {
    focusField(field);
    press(ImGuiKey_End);
    press(ImGuiKey_Backspace);
    press(ImGuiKey_Enter);
    app_.flushFrame();
  }

  const std::string shorterNumber = number.substr(0, number.size() - 1);
  EXPECT_EQ(source(), TextSource(attributes(family.substr(0, family.size() - 1), shorterNumber,
                                            shorterNumber),
                                 "Text"));
}

TEST_F(TextInspectorPanelTest, RenderWithNoLiveAppIsNoOp) {
  TextInspectorPanel panel;

  ImGui::NewFrame();
  ImGui::Begin("##text_inspector_null_app", nullptr, ImGuiWindowFlags_NoSavedSettings);
  EXPECT_FALSE(panel.render(nullptr, /*nowSeconds=*/0.0));
  ImGui::End();
  ImGui::Render();
}

TEST_F(TextInspectorPanelTest, ClearingTrackedTextSelectionCommitsNoCleanMutation) {
  EditorApp app;
  ASSERT_TRUE(app.loadFromString(std::string(kTextDoc)));

  const std::optional<svg::SVGElement> text = app.document().document().querySelector("#t");
  ASSERT_TRUE(text.has_value());
  app.setSelection(*text);

  TextInspectorPanel panel;
  EXPECT_FALSE(RenderPanelFrame(panel, app, /*nowSeconds=*/0.0, "##text_inspector_track_text"));

  app.clearSelection();
  EXPECT_FALSE(RenderPanelFrame(panel, app, /*nowSeconds=*/1.0, "##text_inspector_clear_text"));
  EXPECT_TRUE(app.selectedElements().empty());
  EXPECT_FALSE(app.flushFrame()) << "clearing a clean tracked text edit must not queue a mutation";
}

TEST_F(TextInspectorPanelTest, SwitchingTrackedTextSelectionResyncsWithoutMutation) {
  EditorApp app;
  ASSERT_TRUE(app.loadFromString(
      R"(<svg xmlns="http://www.w3.org/2000/svg" width="100" height="100">
           <text id="a" x="10" y="20">A</text>
           <text id="b" x="10" y="40" font-family="sans" font-size="18">B</text>
         </svg>)"));

  const std::optional<svg::SVGElement> first = app.document().document().querySelector("#a");
  const std::optional<svg::SVGElement> second = app.document().document().querySelector("#b");
  ASSERT_TRUE(first.has_value());
  ASSERT_TRUE(second.has_value());

  TextInspectorPanel panel;
  app.setSelection(*first);
  EXPECT_FALSE(RenderPanelFrame(panel, app, /*nowSeconds=*/0.0, "##text_inspector_first_text"));

  app.setSelection(*second);
  EXPECT_FALSE(RenderPanelFrame(panel, app, /*nowSeconds=*/1.0, "##text_inspector_second_text"));
  ASSERT_EQ(app.selectedElements().size(), 1u);
  EXPECT_EQ(app.selectedElements().front(), *second);
  EXPECT_FALSE(app.flushFrame()) << "switching clean text selections must not queue a mutation";
}

TEST_F(TextInspectorPanelTest, SwitchingTrackedTextToNonTextSelectionClearsTracking) {
  EditorApp app;
  ASSERT_TRUE(app.loadFromString(
      R"(<svg xmlns="http://www.w3.org/2000/svg" width="100" height="100">
           <text id="t" x="10" y="20">Hello</text>
           <rect id="r" x="0" y="0" width="10" height="10"/>
         </svg>)"));

  const std::optional<svg::SVGElement> text = app.document().document().querySelector("#t");
  const std::optional<svg::SVGElement> rect = app.document().document().querySelector("#r");
  ASSERT_TRUE(text.has_value());
  ASSERT_TRUE(rect.has_value());

  TextInspectorPanel panel;
  app.setSelection(*text);
  EXPECT_FALSE(RenderPanelFrame(panel, app, /*nowSeconds=*/0.0, "##text_inspector_text_selection"));

  app.setSelection(*rect);
  EXPECT_FALSE(RenderPanelFrame(panel, app, /*nowSeconds=*/1.0, "##text_inspector_rect_selection"));
  ASSERT_EQ(app.selectedElements().size(), 1u);
  EXPECT_EQ(app.selectedElements().front(), *rect);
  EXPECT_FALSE(app.flushFrame())
      << "switching from text to a non-text selection should only hide UI";
}

TEST_F(TextInspectorPanelTest, RendersSelectedTextWhenOptionalStyleAttributesAreMissing) {
  EditorApp app;
  ASSERT_TRUE(app.loadFromString(std::string(kTextDocWithOnlyStrokeWidth)));

  const std::optional<svg::SVGElement> text = app.document().document().querySelector("#t");
  ASSERT_TRUE(text.has_value());
  app.setSelection(*text);

  TextInspectorPanel panel;

  ImGui::NewFrame();
  ImGui::Begin("##text_inspector_missing_attrs_test", nullptr, ImGuiWindowFlags_NoSavedSettings);
  EXPECT_FALSE(panel.render(&app, /*nowSeconds=*/0.0));
  ImGui::End();
  ImGui::Render();

  EXPECT_EQ(app.selectedElements().size(), 1u);
}

}  // namespace
}  // namespace donner::editor
