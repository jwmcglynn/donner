#pragma once
/// @file

#include <cstdint>
#include <ostream>
#include <span>
#include <string_view>

#include "donner/base/PackagedResource.h"

namespace donner::editor {

/// Lazy immutable sample source. Enumerating IDs and titles does not read payload bytes.
struct EditorSampleSource {
  const PackagedResource& resource;
  std::string_view view() const;
  ResourceLease lease() const { return ResourceLease(resource); }
  operator std::string_view() const { return view(); }
  bool empty() const { return view().empty(); }
  /// Request bytes outside document access. Browser completion is polled by the owning frame.
  bool request() const;
};

/// Relative GPU work expected for the card's first preview submission.
enum class EditorSamplePreviewWork : std::uint8_t {
  Ordinary,     ///< Preview that renders without filter effects.
  FilterHeavy,  ///< Preview whose filters make its first submission expensive; admitted last.
};

/// Writes the enumerator name, for test diagnostics.
std::ostream& operator<<(std::ostream& os, EditorSamplePreviewWork work);

/// One built-in SVG document that can be loaded by editor UI surfaces.
///
/// The application resource session owns backing bytes. Keep it alive while consuming sources.
struct EditorSample {
  std::string_view id;        ///< Stable ASCII identifier used by UI state and commands.
  std::string_view title;     ///< Human-readable sample-picker label.
  EditorSampleSource source;  ///< Deferred complete SVG document source.
  EditorSamplePreviewWork previewWork =
      EditorSamplePreviewWork::Ordinary;  ///< Immutable admission class for its preview.
};

/// Return the bounded, ordered set of built-in editor samples.
[[nodiscard]] std::span<const EditorSample> GetEditorSampleCatalog() noexcept;

/// Find a built-in sample by its stable ASCII ID, or return nullptr.
[[nodiscard]] const EditorSample* FindEditorSample(std::string_view id) noexcept;

}  // namespace donner::editor
