#pragma once
/// @file

#include <optional>
#include <string_view>

#include "donner/base/FileOffset.h"
#include "donner/base/ParseDiagnostic.h"
#include "donner/base/ParseWarningSink.h"
#include "donner/base/xml/XMLQualifiedName.h"

namespace donner::svg {

class SVGElement;

/// Lightweight context for applying SVG attributes into ECS components during parsing or editing.
/// Function pointers avoid heap allocations and keep parser-only binaries free of edit callbacks.
struct AttributeParseContext {
  using RemapDiagnosticFn = ParseDiagnostic (*)(void* userData, ParseDiagnostic&& error,
                                                std::string_view value);
  using AttributeLocationFn = std::optional<SourceRange> (*)(void* userData,
                                                             const SVGElement& element,
                                                             const xml::XMLQualifiedNameRef& name);

  /// Warning sink receiving non-fatal attribute diagnostics.
  ParseWarningSink* warningSink = nullptr;
  /// Optional opaque callback context owned by the caller.
  void* userData = nullptr;
  /// Optional diagnostic remapper translating subparser offsets into document coordinates.
  RemapDiagnosticFn remapDiagnostic = nullptr;
  /// Optional source-location lookup for attribute warnings emitted without a subparser.
  AttributeLocationFn attributeLocation = nullptr;
  /// When true, unknown non-namespaced attributes warn and are removed after parsing.
  bool disableUserAttributes = false;
  /// When true, common attributes are skipped and only recorded in fellThroughToCommonAttributes.
  bool typedAttributesOnly = false;
  /// Set when an attribute fell through to the common attribute path in typed-only mode.
  bool fellThroughToCommonAttributes = false;

  /// Returns true when non-fatal diagnostics are collected.
  bool warningsEnabled() const { return warningSink != nullptr && warningSink->isEnabled(); }

  /// Appends a diagnostic directly to the warning sink.
  void addWarning(ParseDiagnostic&& warning) {
    if (warningSink != nullptr) {
      warningSink->add(std::move(warning));
    }
  }

  /// Appends a subparser diagnostic, remapping it to document coordinates when configured.
  void addSubparserWarning(ParseDiagnostic&& warning, std::string_view value) {
    if (warningSink == nullptr) {
      return;
    }
    if (remapDiagnostic != nullptr) {
      warningSink->add([&] { return remapDiagnostic(userData, std::move(warning), value); });
    } else {
      warningSink->add(std::move(warning));
    }
  }

  /// Looks up the source range of \p name on \p element, if the caller tracks source positions.
  std::optional<SourceRange> getAttributeLocation(const SVGElement& element,
                                                  const xml::XMLQualifiedNameRef& name) const {
    return attributeLocation != nullptr ? attributeLocation(userData, element, name) : std::nullopt;
  }

  /// Records that an attribute fell through to common attribute handling.
  void noteCommonAttributeFallThrough() { fellThroughToCommonAttributes = true; }

  /// Returns and clears whether an attribute fell through to common attribute handling.
  bool takeCommonAttributeFallThrough() {
    const bool fell = fellThroughToCommonAttributes;
    fellThroughToCommonAttributes = false;
    return fell;
  }
};

/**
 * Parse and apply an XML attribute to \p element directly into its typed ECS components and
 * presentation attributes, without writing back to source or invoking live-style edit routing.
 *
 * Used by both SVG document loading and the edit-time attribute applier.
 *
 * @param context Parse context for warnings and flags.
 * @param element Target SVG element.
 * @param name Qualified XML attribute name.
 * @param value Raw attribute value.
 * @return Fatal parse diagnostic, if any.
 */
std::optional<ParseDiagnostic> ApplyLoadedElementAttribute(AttributeParseContext& context,
                                                           SVGElement& element,
                                                           const xml::XMLQualifiedNameRef& name,
                                                           std::string_view value) noexcept;

/**
 * Apply a common (id, class, style, conditional-processing, presentation, or generic) attribute
 * during document loading, without invoking live-style edit routing.
 *
 * @param element Target SVG element.
 * @param name Qualified XML attribute name.
 * @param value Raw attribute value.
 * @param[out] consumedAsPresentationAttribute Optional output flag set when recognized as a
 *   presentation attribute.
 * @return Parse diagnostic, if the presentation attribute value was invalid.
 */
std::optional<ParseDiagnostic> ApplyLoadedCommonAttribute(
    SVGElement& element, const xml::XMLQualifiedNameRef& name, std::string_view value,
    bool* consumedAsPresentationAttribute = nullptr);

/**
 * Remove a common attribute during document loading, without invoking live-style edit routing.
 */
void RemoveLoadedCommonAttribute(SVGElement& element, const xml::XMLQualifiedNameRef& name);

}  // namespace donner::svg
