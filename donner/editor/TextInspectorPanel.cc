#include "donner/editor/TextInspectorPanel.h"

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <string>
#include <string_view>
#include <vector>

#include "donner/base/xml/XMLQualifiedName.h"
#include "donner/editor/EditorApp.h"
#include "donner/editor/EditorCommand.h"
#include "donner/editor/ImGuiIncludes.h"
#include "donner/svg/SVGElement.h"
#include "donner/svg/SVGTextElement.h"
#include "donner/svg/resources/FontCatalog.h"
#include "misc/cpp/imgui_stdlib.h"

namespace donner::editor {

namespace internal {

/// Formats an RGBA float color (each component 0..1) as `#rrggbb` (opaque) or
/// `#rrggbbaa` (translucent).
std::string FormatColor(const std::array<float, 4>& color) {
  auto toByte = [](float channel) {
    const float clamped = std::clamp(channel, 0.0f, 1.0f);
    return static_cast<int>(std::lround(clamped * 255.0f));
  };
  char out[10];
  if (toByte(color[3]) >= 255) {
    std::snprintf(out, sizeof(out), "#%02x%02x%02x", toByte(color[0]), toByte(color[1]),
                  toByte(color[2]));
  } else {
    std::snprintf(out, sizeof(out), "#%02x%02x%02x%02x", toByte(color[0]), toByte(color[1]),
                  toByte(color[2]), toByte(color[3]));
  }
  return std::string(out);
}

/// Returns the lone selected `<text>` element, or `std::nullopt`.
std::optional<svg::SVGElement> SingleSelectedText(EditorApp& app) {
  const std::vector<svg::SVGElement>& selection = app.selectedElements();
  if (selection.size() != 1u) {
    return std::nullopt;
  }
  if (selection.front().type() != svg::ElementType::Text) {
    return std::nullopt;
  }
  return selection.front();
}

/// Shows the resolved family and whether rendering currently uses fallback glyphs.
void RenderFontAvailability(const svg::FontCatalog* fontCatalog, std::string_view typedFamily) {
  if (fontCatalog != nullptr) {
    if (!typedFamily.empty()) {
      if (const std::optional<svg::FontFamilyInfo> resolved = fontCatalog->find(typedFamily)) {
        const auto availability = fontCatalog->availability(typedFamily, {});
        if (availability.state == svg::FontAssetState::Failed) {
          ImGui::TextDisabled("%s unavailable - using fallback", resolved->family.c_str());
        } else if (availability.state != svg::FontAssetState::Ready) {
          ImGui::TextDisabled("Loading %s - using fallback", resolved->family.c_str());
        } else {
          ImGui::TextDisabled("Available: %s (%s)", resolved->family.c_str(),
                              resolved->source == svg::FontSource::Bundled ? "bundled" : "system");
        }
      } else {
        ImGui::TextDisabled("Not installed - falls back to Public Sans");
      }
    }
  }
}

}  // namespace internal

using internal::FormatColor;
using internal::SingleSelectedText;

namespace {

/// Whether the content field can edit \p text. Writing the field replaces all children.
bool IsContentEditable(const svg::SVGElement& text) {
  return text.withReadAccess(
      [&text](svg::DocumentReadAccess&, EntityHandle) { return !text.firstChild().has_value(); });
}

std::string ReadContent(const svg::SVGElement& text) {
  return text.withReadAccess(
      [&text](svg::DocumentReadAccess&, EntityHandle) { return text.textContent().str(); });
}

}  // namespace

void TextInspectorPanel::resetEdits() {
  for (TextField* field : {&content_, &fontFamily_, &fontSize_, &strokeWidth_}) {
    field->active = false;
    field->changed = false;
  }
  fillDragBeforeSource_.reset();
  strokeDragBeforeSource_.reset();
}

void TextInspectorPanel::refillIdleFields(const svg::SVGElement& text) {
  // §concurrent-dom: the live editor keeps the document in ThreadingMode::ConcurrentDom, so reading
  // textContent()/attributes (raw ECS access) from this UI-thread render path needs a scoped read
  // access - without it `SVGElement::textContent()` trips the access assert and aborts.
  text.withReadAccess([&](svg::DocumentReadAccess&, EntityHandle) {
    if (!content_.active && !content_.changed) {
      content_.text = text.textContent().str();
    }

    const auto refill = [&text](TextField& field, std::string_view name) {
      if (!field.active && !field.changed) {
        const auto value = text.getAttribute(xml::XMLQualifiedNameRef(name));
        field.text = value.has_value() ? value->str() : std::string();
      }
    };
    refill(fontFamily_, "font-family");
    refill(fontSize_, "font-size");
    refill(strokeWidth_, "stroke-width");
  });
}

bool TextInspectorPanel::commitPendingContent(EditorApp& liveApp) {
  if (!content_.changed || !trackedElement_.has_value() || !liveApp.document().hasDocument()) {
    return false;
  }
  content_.changed = false;
  if (!IsContentEditable(*trackedElement_) || ReadContent(*trackedElement_) == content_.text) {
    return false;
  }
  const std::string beforeSource(liveApp.document().document().source());
  liveApp.applyMutation(EditorCommand::SetTextContentCommand(*trackedElement_, content_.text));
  liveApp.recordDocumentSourceUndoOnNextFlush("Edit text", *trackedElement_, beforeSource,
                                              /*preserveSelection=*/true);
  return true;
}

bool TextInspectorPanel::commitPendingColorEdits(EditorApp& liveApp) {
  bool committed = false;
  if (fillDragBeforeSource_.has_value()) {
    if (trackedElement_.has_value()) {
      liveApp.recordDocumentSourceUndoOnNextFlush(
          "Change text fill", *trackedElement_, *fillDragBeforeSource_, /*preserveSelection=*/true);
      committed = true;
    }
    fillDragBeforeSource_.reset();
  }
  if (strokeDragBeforeSource_.has_value()) {
    if (trackedElement_.has_value()) {
      liveApp.recordDocumentSourceUndoOnNextFlush("Change text stroke", *trackedElement_,
                                                  *strokeDragBeforeSource_,
                                                  /*preserveSelection=*/true);
      committed = true;
    }
    strokeDragBeforeSource_.reset();
  }
  return committed;
}

namespace {

bool ApplyTrackedAttribute(EditorApp& liveApp, const std::optional<svg::SVGElement>& trackedElement,
                           std::string_view label, std::string_view attrName,
                           std::string_view attrValue) {
  if (!liveApp.document().hasDocument()) {
    return false;
  }
  const std::string beforeSource(liveApp.document().document().source());
  if (!liveApp.setAttributeOnSelection(attrName, attrValue)) {
    return false;
  }
  if (trackedElement.has_value()) {
    liveApp.recordDocumentSourceUndoOnNextFlush(std::string(label), *trackedElement, beforeSource,
                                                /*preserveSelection=*/true);
  }
  return true;
}

bool RenderTrackedColorField(EditorApp& liveApp,
                             const std::optional<svg::SVGElement>& trackedElement,
                             const char* title, std::array<float, 4>& color,
                             std::optional<std::string>& dragBeforeSource,
                             std::string_view undoLabel, std::string_view attrName) {
  bool mutated = false;
  if (ImGui::ColorEdit4(title, color.data()) && liveApp.document().hasDocument()) {
    if (!dragBeforeSource.has_value()) {
      dragBeforeSource = std::string(liveApp.document().document().source());
    }
    mutated = liveApp.setAttributeOnSelection(attrName, FormatColor(color));
  }
  if (ImGui::IsItemDeactivatedAfterEdit() && dragBeforeSource.has_value()) {
    if (trackedElement.has_value()) {
      liveApp.recordDocumentSourceUndoOnNextFlush(std::string(undoLabel), *trackedElement,
                                                  *dragBeforeSource, /*preserveSelection=*/true);
      mutated = true;
    }
    dragBeforeSource.reset();
  }
  return mutated;
}

}  // namespace

void TextInspectorPanel::dropAttributeEditsOnEscape() {
  if (ImGui::IsKeyPressed(ImGuiKey_Escape)) {
    for (TextField* field : {&fontFamily_, &fontSize_, &strokeWidth_}) {
      field->changed = field->changed && !field->active;
    }
  }
}

bool TextInspectorPanel::renderAttributeField(EditorApp& liveApp, const char* title,
                                              TextField& field, int flags,
                                              std::string_view undoLabel,
                                              std::string_view attrName) {
  if (ImGui::InputText(title, &field.text, flags)) {
    field.changed = true;
  }
  const bool wasActive = field.active;
  field.active = ImGui::IsItemActive();
  if (wasActive && !field.active && ImGui::IsKeyPressed(ImGuiKey_Escape)) {
    // Drop the typed text, and the text from before the typing, which ImGui reports as an edit. The
    // element can have changed since.
    field.changed = false;
  }
  if (field.active || !field.changed) {
    return false;
  }
  field.changed = false;
  return ApplyTrackedAttribute(liveApp, trackedElement_, undoLabel, attrName, field.text);
}

bool TextInspectorPanel::renderContentField(EditorApp& liveApp, const svg::SVGElement& text,
                                            double nowSeconds) {
  const bool editable = IsContentEditable(text);
  if (ImGui::InputText("Content", &content_.text, editable ? 0 : ImGuiInputTextFlags_ReadOnly)) {
    content_.changed = true;
    contentLastEditSeconds_ = nowSeconds;
  }
  content_.active = ImGui::IsItemActive();
  const bool idleCommit =
      content_.changed && (nowSeconds - contentLastEditSeconds_) >= kContentCommitIdleSeconds;
  const bool commit = ImGui::IsItemDeactivatedAfterEdit() || idleCommit;
  const bool queued = commit && commitPendingContent(liveApp);
  if (!editable) {
    ImGui::TextDisabled("Has nested elements. Edit the text in the source.");
  }
  return queued;
}

bool TextInspectorPanel::render(EditorApp* liveApp, double nowSeconds,
                                const svg::FontCatalog* fontCatalog) {
  if (liveApp == nullptr) {
    dropAttributeEditsOnEscape();
    return false;
  }

  std::optional<svg::SVGElement> text = SingleSelectedText(*liveApp);
  if (!text.has_value()) {
    // Commit any pending edit before the panel goes away so no keystrokes are
    // lost when the selection changes.
    bool queued = false;
    if (trackedElement_.has_value()) {
      queued = commitPendingContent(*liveApp) || queued;
      queued = commitPendingColorEdits(*liveApp) || queued;
    }
    trackedElement_.reset();
    return queued;
  }

  bool queuedMutation = false;

  if (!trackedElement_.has_value() || *trackedElement_ != *text) {
    // Commit edits to the previously-tracked element before switching.
    if (trackedElement_.has_value()) {
      queuedMutation = commitPendingContent(*liveApp) || queuedMutation;
      queuedMutation = commitPendingColorEdits(*liveApp) || queuedMutation;
    }
    trackedElement_ = text;
    resetEdits();
  }
  refillIdleFields(*text);

  ImGui::SeparatorText("Text");

  queuedMutation = renderContentField(*liveApp, *text, nowSeconds) || queuedMutation;
  queuedMutation = renderAttributeField(*liveApp, "Font family", fontFamily_, 0,
                                        "Change font family", "font-family") ||
                   queuedMutation;
  internal::RenderFontAvailability(fontCatalog, fontFamily_.text);

  queuedMutation =
      renderAttributeField(*liveApp, "Font size", fontSize_, ImGuiInputTextFlags_CharsDecimal,
                           "Change font size", "font-size") ||
      queuedMutation;
  queuedMutation = RenderTrackedColorField(*liveApp, trackedElement_, "Fill", fillColor_,
                                           fillDragBeforeSource_, "Change text fill", "fill") ||
                   queuedMutation;
  queuedMutation =
      RenderTrackedColorField(*liveApp, trackedElement_, "Stroke", strokeColor_,
                              strokeDragBeforeSource_, "Change text stroke", "stroke") ||
      queuedMutation;
  queuedMutation =
      renderAttributeField(*liveApp, "Stroke width", strokeWidth_, ImGuiInputTextFlags_CharsDecimal,
                           "Change stroke width", "stroke-width") ||
      queuedMutation;

  return queuedMutation;
}

}  // namespace donner::editor
