#pragma once
/// @file

#include <optional>
#include <string_view>

#include "donner/base/EcsRegistry.h"
#include "donner/base/FileOffset.h"
#include "donner/base/RcString.h"
#include "donner/css/MediaEnvironment.h"
#include "donner/svg/components/StylesheetComponent.h"

namespace donner::svg::components {

/// Parsed metadata for an external stylesheet linked via `<?xml-stylesheet?>` or XHTML `<link>`.
struct ExternalStylesheetSpec {
  RcString href;   ///< External stylesheet URI.
  RcString type;   ///< Optional MIME type (empty or `text/css`).
  RcString media;  ///< Optional media query list.
};

/**
 * Parse W3C `xml-stylesheet` processing-instruction pseudo-attributes.
 *
 * Returns `std::nullopt` if malformed, missing or empty `href`, `alternate="yes"`, non-CSS `type`,
 * or exceeding the pseudo-attribute cap.
 *
 * @param data Processing-instruction data payload (everything after `<?xml-stylesheet`).
 */
std::optional<ExternalStylesheetSpec> ParseXmlStylesheetPseudoAttributes(std::string_view data);

/**
 * Attach or replace a document-linked \ref StylesheetComponent on \p handle using the document's
 * current \ref MediaEnvironment.
 *
 * @param handle Entity receiving the linked stylesheet component.
 * @param spec External stylesheet target, type, and media query.
 * @param sourceOffset Source offset of the linking node.
 */
void AttachExternalStylesheet(EntityHandle handle, const ExternalStylesheetSpec& spec,
                              FileOffset sourceOffset);

/**
 * Get what a document's media queries are evaluated against: the host's media settings, and the
 * document's media viewport, or else its canvas size, or else the default viewport. The size of the
 * root element is never used, since stylesheets can change it.
 *
 * @param registry Registry of the document.
 */
css::MediaEnvironment DocumentMediaEnvironment(const Registry& registry);

/**
 * Reevaluate the media conditions of every stylesheet after the document's media environment
 * changed. Nothing is parsed again. The caller restyles the document if this returns true.
 *
 * @param registry Registry of the document.
 * @return True if the rules that apply may have changed.
 */
bool UpdateStylesheetMedia(Registry& registry);

/**
 * Get the stylesheet of an \ref xml_style element, creating one that uses the document's media
 * environment if it has none.
 *
 * @param handle Entity of the element.
 */
StylesheetComponent& GetOrCreateStylesheet(EntityHandle handle);

}  // namespace donner::svg::components
