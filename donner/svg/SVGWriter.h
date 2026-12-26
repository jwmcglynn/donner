#pragma once
/// @file

#include <string>

#include "donner/base/Expected.h"
#include "donner/base/xml/XMLWriter.h"

namespace donner::svg {

class SVGDocument;

/**
 * Write \p document as well-formed SVG/XML without adding formatting whitespace.
 * Refuses unrepresentable names or characters with \ref xml::WriteError instead of omitting them.
 *
 * Works on both parsed documents and documents built programmatically.
 *
 * @param document Document to serialize.
 * @return Serialized SVG bytes, or a \ref xml::WriteError.
 */
Expected<std::string, xml::WriteError> WriteSvg(const SVGDocument& document);

}  // namespace donner::svg
