#include <gtest/gtest.h>

#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <numbers>
#include <sstream>
#include <string>
#include <system_error>

#include "donner/base/ParseWarningSink.h"
#include "donner/editor/DocumentSave.h"
#include "donner/editor/EditorApp.h"
#include "donner/editor/tests/BitmapGoldenCompare.h"
#include "donner/svg/SVGDocument.h"
#include "donner/svg/SVGGeometryElement.h"
#include "donner/svg/SVGTextElement.h"
#include "donner/svg/parser/SVGParser.h"
#include "donner/svg/properties/PropertyRegistry.h"
#include "donner/svg/renderer/Renderer.h"

namespace donner::editor {
namespace {

struct TempFileGuard {
  std::filesystem::path path;

  ~TempFileGuard() {
    std::error_code ec;
    std::filesystem::remove(path, ec);
  }
};

std::filesystem::path WritableTempDir() {
  if (const char* testTmpDir = std::getenv("TEST_TMPDIR");
      testTmpDir != nullptr && testTmpDir[0] != '\0') {
    return std::filesystem::path(testTmpDir);
  }
  return std::filesystem::temp_directory_path();
}

std::string LoadOpticalPillFixture() {
  std::ifstream file("donner/svg/renderer/testdata/regressions/optical_pill_button.svg");
  EXPECT_TRUE(file.is_open()) << "Failed to open optical_pill_button.svg fixture";
  std::ostringstream buffer;
  buffer << file.rdbuf();
  return buffer.str();
}

std::string FormatPx(double px) {
  char buf[64];
  std::snprintf(buf, sizeof(buf), "%.4fpx", px);
  return std::string(buf);
}

void ApplyStyleSubstringEdit(EditorApp& app, std::string_view label, std::string_view from,
                             std::string_view to) {
  auto& svgDoc = app.document().document();
  const std::string before(svgDoc.source());
  const std::size_t pos = before.find(from);
  ASSERT_NE(pos, std::string::npos) << "Substring not found in source: " << from;

  std::string after = before;
  after.replace(pos, from.size(), to);

  const auto result = svgDoc.applySourceEdit(xml::XMLEditIntent{
      .range = {FileOffset::Offset(pos), FileOffset::Offset(pos + from.size())},
      .replacement = std::string(to),
      .sourceVersion = svgDoc.sourceVersion(),
  });
  ASSERT_TRUE(result.applied);
  ASSERT_FALSE(result.diagnostic.has_value()) << *result.diagnostic;

  app.undoTimeline().record(std::string(label),
                            UndoSnapshot{.kind = UndoSnapshot::Kind::DocumentSource,
                                         .element = svgDoc.svgElement(),
                                         .documentSource = before},
                            UndoSnapshot{.kind = UndoSnapshot::Kind::DocumentSource,
                                         .element = svgDoc.svgElement(),
                                         .documentSource = std::string(svgDoc.source())});
  std::ignore = app.flushFrame();
}

void RefreshLabelAdvanceFromLiveMetrics(EditorApp& app, std::string_view label) {
  auto& svgDoc = app.document().document();
  auto textEl = svgDoc.querySelector("#label");
  ASSERT_TRUE(textEl.has_value());
  const double measured = textEl->cast<svg::SVGTextElement>().getComputedTextLength();
  ASSERT_GT(measured, 0.0);

  const std::string source(svgDoc.source());
  const std::string_view prefix = "--label-advance: ";
  const std::size_t start = source.find(prefix);
  ASSERT_NE(start, std::string::npos);
  const std::size_t semi = source.find(';', start + prefix.size());
  ASSERT_NE(semi, std::string::npos);
  const std::string oldDecl = source.substr(start, semi - start);
  const std::string newDecl = std::string(prefix) + FormatPx(measured);
  ApplyStyleSubstringEdit(app, label, oldDecl, newDecl);
}

TEST(OpticalPillEditorRoundTripTest, EditUndoRedoSaveAndReopenPreservesCssMathAndPixels) {
  const std::string initialSource = LoadOpticalPillFixture();

  EditorApp app;
  ASSERT_TRUE(app.loadFromString(initialSource));
  std::ignore = app.flushFrame();

  const Vector2i initialSize = app.document().document().canvasSize();
  EXPECT_EQ(initialSize.y, 36);

  // 1. Edit --inset: 8px -> 12px (switches max() from RHS to LHS branch, height 36 -> 44).
  ApplyStyleSubstringEdit(app, "Increase inset", "--inset: 8px;", "--inset: 12px;");
  const Vector2i inset12Size = app.document().document().canvasSize();
  EXPECT_EQ(inset12Size.y, 44);
  EXPECT_GT(inset12Size.x, initialSize.x);

  // 2. Edit font-size: 16px -> 20px and line-height: 20px -> 24px, then refresh --label-advance.
  ApplyStyleSubstringEdit(app, "Increase font-size", "font-size: 16px;", "font-size: 20px;");
  ApplyStyleSubstringEdit(app, "Increase line-height", "line-height: 20px;", "line-height: 24px;");
  RefreshLabelAdvanceFromLiveMetrics(app, "Refresh label advance after font resize");
  const Vector2i largerFontSize = app.document().document().canvasSize();
  EXPECT_EQ(largerFontSize.y, 48);  // 2 * (12 + 0.5 * 24) = 48
  EXPECT_GT(largerFontSize.x, inset12Size.x);

  // 3. Switch data-icon="leading" -> "trailing" -> "none" -> "trailing".
  ApplyStyleSubstringEdit(app, "Trailing icon", R"(data-icon="leading")",
                          R"(data-icon="trailing")");
  ApplyStyleSubstringEdit(app, "Hide icon", R"(data-icon="trailing")", R"(data-icon="none")");
  const Vector2i noneIconSize = app.document().document().canvasSize();
  EXPECT_LT(noneIconSize.x, largerFontSize.x);
  EXPECT_EQ(app.document().document().querySelector("#icon")->getComputedStyle().display.get(),
            svg::Display::None);

  ApplyStyleSubstringEdit(app, "Restore trailing icon", R"(data-icon="none")",
                          R"(data-icon="trailing")");

  // 4. Edit <text id="label"> content ("Continue" -> "Save changes") and refresh --label-advance.
  ApplyStyleSubstringEdit(app, "Edit pill label", ">Continue</text>", ">Save changes</text>");
  RefreshLabelAdvanceFromLiveMetrics(app, "Refresh label advance after label edit");
  const Vector2i finalSize = app.document().document().canvasSize();
  EXPECT_GT(finalSize.x, largerFontSize.x);
  const std::string finalSource(app.document().document().source());

  // 5. Walk undo all the way back to initial state, then redo all the way forward.
  int undoSteps = 0;
  while (app.undoTimeline().canUndo()) {
    app.undo();
    std::ignore = app.flushFrame();
    ++undoSteps;
  }
  EXPECT_GE(undoSteps, 8);
  EXPECT_EQ(app.document().document().source(), initialSource);
  EXPECT_EQ(app.document().document().canvasSize(), initialSize);

  int redoSteps = 0;
  while (app.undoTimeline().canRedo()) {
    app.redo();
    std::ignore = app.flushFrame();
    ++redoSteps;
  }
  EXPECT_EQ(redoSteps, undoSteps);
  EXPECT_EQ(app.document().document().source(), finalSource);
  EXPECT_EQ(app.document().document().canvasSize(), finalSize);

  // 6. Save to disk and verify authored CSS math & custom properties survive unflattened.
  const TempFileGuard tempFile{WritableTempDir() / "optical_pill_round_trip_saved.svg"};
  const std::filesystem::path& tempPath = tempFile.path;
  const DocumentSaveResult saved = SaveSourceToPath(tempPath, finalSource);
  ASSERT_TRUE(saved.ok()) << saved.message;

  std::ifstream reopenedFile(tempPath);
  ASSERT_TRUE(reopenedFile.is_open());
  std::ostringstream reopenedBuffer;
  reopenedBuffer << reopenedFile.rdbuf();
  const std::string diskSource = reopenedBuffer.str();
  EXPECT_EQ(diskSource, finalSource);
  EXPECT_NE(diskSource.find("--inset: 12px;"), std::string::npos);
  EXPECT_NE(diskSource.find("--radius: calc(var(--inset) + 0.5lh);"), std::string::npos);
  EXPECT_NE(diskSource.find("--icon-gap: max(var(--inset), var(--space) - (1lh - 1cap) / 2);"),
            std::string::npos);
  EXPECT_NE(diskSource.find("--text-end: calc(var(--space) + var(--radius) * (1 - pi / 4));"),
            std::string::npos);
  EXPECT_NE(diskSource.find("scale(calc(1lh / 24px))"), std::string::npos);

  // 7. Reopen in a fresh SVGDocument and verify identical geometry and pixels.
  svg::Renderer beforeRenderer;
  beforeRenderer.draw(app.document().document());
  const svg::RendererBitmap beforeBitmap = beforeRenderer.takeSnapshot();

  ParseWarningSink warnings = ParseWarningSink::Disabled();
  auto reparsed = svg::parser::SVGParser::ParseSVG(diskSource, warnings);
  ASSERT_FALSE(reparsed.hasError()) << reparsed.error().reason;
  svg::SVGDocument reopenedDoc = std::move(reparsed.result());

  svg::Renderer afterRenderer;
  afterRenderer.draw(reopenedDoc);
  const svg::RendererBitmap afterBitmap = afterRenderer.takeSnapshot();

  EXPECT_EQ(reopenedDoc.canvasSize(), finalSize);
  tests::CompareBitmapToBitmap(afterBitmap, beforeBitmap, "optical_pill_editor_round_trip",
                               tests::PixelmatchIdentityParams());
}

}  // namespace
}  // namespace donner::editor
