#include "donner/editor/TextInspectorPanel.h"

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstring>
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

namespace donner::editor {

namespace internal {

/// Copies `value` into a fixed-size, null-terminated buffer.
template <std::size_t N>
void AssignBuffer(std::array<char, N>& buffer, std::string_view value) {
  const std::size_t count = std::min(value.size(), N - 1u);
  std::memcpy(buffer.data(), value.data(), count);
  buffer[count] = '\0';
}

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

using internal::AssignBuffer;
using internal::FormatColor;
using internal::SingleSelectedText;

void TextInspectorPanel::syncBuffersFromSelection(const svg::SVGElement& text) {
  // §concurrent-dom: the live editor keeps the document in ThreadingMode::ConcurrentDom, so reading
  // textContent()/attributes (raw ECS access) from this UI-thread render path needs a scoped read
  // access - without it `SVGTextContentElement::textContent()` trips the access assert and aborts.
  text.withReadAccess([&](svg::DocumentReadAccess&, EntityHandle) {
    if (text.isa<svg::SVGTextElement>()) {
      AssignBuffer(contentBuffer_,
                   std::string_view(text.cast<svg::SVGTextElement>().textContent()));
    } else {
      AssignBuffer(contentBuffer_, "");
    }

    if (auto family = text.getAttribute(xml::XMLQualifiedNameRef("font-family"))) {
      AssignBuffer(fontFamilyBuffer_, std::string_view(*family));
    } else {
      AssignBuffer(fontFamilyBuffer_, "");
    }

    if (auto size = text.getAttribute(xml::XMLQualifiedNameRef("font-size"))) {
      AssignBuffer(fontSizeBuffer_, std::string_view(*size));
    } else {
      AssignBuffer(fontSizeBuffer_, "");
    }

    if (auto strokeWidth = text.getAttribute(xml::XMLQualifiedNameRef("stroke-width"))) {
      AssignBuffer(strokeWidthBuffer_, std::string_view(*strokeWidth));
    } else {
      AssignBuffer(strokeWidthBuffer_, "");
    }
  });

  contentDirty_ = false;
  fillDragBeforeSource_.reset();
  strokeDragBeforeSource_.reset();
}

bool TextInspectorPanel::commitPendingContent(EditorApp& liveApp) {
  if (!contentDirty_ || !trackedElement_.has_value() || !liveApp.document().hasDocument()) {
    return false;
  }
  const std::string beforeSource(liveApp.document().document().source());
  liveApp.applyMutation(
      EditorCommand::SetTextContentCommand(*trackedElement_, std::string(contentBuffer_.data())));
  liveApp.recordDocumentSourceUndoOnNextFlush("Edit text", *trackedElement_, beforeSource);
  contentDirty_ = false;
  return true;
}

bool TextInspectorPanel::commitPendingColorEdits(EditorApp& liveApp) {
  bool committed = false;
  if (fillDragBeforeSource_.has_value()) {
    if (trackedElement_.has_value()) {
      liveApp.recordDocumentSourceUndoOnNextFlush("Change text fill", *trackedElement_,
                                                  *fillDragBeforeSource_);
      committed = true;
    }
    fillDragBeforeSource_.reset();
  }
  if (strokeDragBeforeSource_.has_value()) {
    if (trackedElement_.has_value()) {
      liveApp.recordDocumentSourceUndoOnNextFlush("Change text stroke", *trackedElement_,
                                                  *strokeDragBeforeSource_);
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
    liveApp.recordDocumentSourceUndoOnNextFlush(std::string(label), *trackedElement, beforeSource);
  }
  return true;
}

bool RenderTrackedTextField(EditorApp& liveApp,
                            const std::optional<svg::SVGElement>& trackedElement, const char* title,
                            char* buffer, size_t bufferSize, ImGuiInputTextFlags flags,
                            std::string_view undoLabel, std::string_view attrName) {
  ImGui::InputText(title, buffer, bufferSize, flags);
  if (ImGui::IsItemDeactivatedAfterEdit()) {
    return ApplyTrackedAttribute(liveApp, trackedElement, undoLabel, attrName, buffer);
  }
  return false;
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
                                                  *dragBeforeSource);
      mutated = true;
    }
    dragBeforeSource.reset();
  }
  return mutated;
}

}  // namespace

bool TextInspectorPanel::render(EditorApp* liveApp, double nowSeconds,
                                const svg::FontCatalog* fontCatalog) {
  if (liveApp == nullptr) {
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
    syncBuffersFromSelection(*text);
  }

  ImGui::SeparatorText("Text");

  // Content: debounced into one undo entry on focus loss or idle.
  if (ImGui::InputText("Content", contentBuffer_.data(), contentBuffer_.size())) {
    contentDirty_ = true;
    contentLastEditSeconds_ = nowSeconds;
  }
  const bool idleCommit =
      contentDirty_ && (nowSeconds - contentLastEditSeconds_) >= kContentCommitIdleSeconds;
  if (ImGui::IsItemDeactivatedAfterEdit() || idleCommit) {
    queuedMutation = commitPendingContent(*liveApp) || queuedMutation;
  }

  queuedMutation =
      RenderTrackedTextField(*liveApp, trackedElement_, "Font family", fontFamilyBuffer_.data(),
                             fontFamilyBuffer_.size(), 0, "Change font family", "font-family") ||
      queuedMutation;
  internal::RenderFontAvailability(fontCatalog, fontFamilyBuffer_.data());

  queuedMutation =
      RenderTrackedTextField(*liveApp, trackedElement_, "Font size", fontSizeBuffer_.data(),
                             fontSizeBuffer_.size(), ImGuiInputTextFlags_CharsDecimal,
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
      RenderTrackedTextField(*liveApp, trackedElement_, "Stroke width", strokeWidthBuffer_.data(),
                             strokeWidthBuffer_.size(), ImGuiInputTextFlags_CharsDecimal,
                             "Change stroke width", "stroke-width") ||
      queuedMutation;

  return queuedMutation;
}

}  // namespace donner::editor
