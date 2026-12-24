#pragma once
/// @file

#include "donner/base/EcsRegistry.h"
#include "donner/css/MediaEnvironment.h"
#include "donner/svg/components/StylesheetComponent.h"

namespace donner::svg::components {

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
