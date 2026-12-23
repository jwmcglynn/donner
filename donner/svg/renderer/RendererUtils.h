#pragma once
/// @file

#include <functional>

#include "donner/base/ParseWarningSink.h"
#include "donner/svg/SVGDocument.h"
#include "donner/svg/components/style/StylePassScheduler.h"

namespace donner::svg {

/**
 * Utility functions for the renderer.
 */
class RendererUtils {
public:
  /**
   * Prepare the document for rendering, instantiating computed components and the rendering tree.
   *
   * @param document Document to prepare.
   * @param verbose If true, enable verbose logging.
   * @param warningSink Sink to collect warnings.
   * @param scheduler Optional scheduler borrowed during document preparation.
   *
   * The caller is expected to draw the prepared document: this consumes the
   * \ref components::DirtyFlagsComponent::ContentFrame marks of bound frames, which the draw
   * reads. Only the first drawing preparation after a binding sees them; see that flag.
   */
  static void prepareDocumentForRendering(SVGDocument& document, bool verbose,
                                          ParseWarningSink& warningSink,
                                          StylePassScheduler scheduler = {});

  /**
   * Prepare the document for rendering while polling @p shouldCancel between preparation phases
   * and render-tree traversal nodes.
   *
   * @param document Document to prepare.
   * @param verbose If true, enable verbose logging.
   * @param warningSink Sink to collect warnings.
   * @param shouldCancel Optional cancellation callback polled during preparation.
   * @param scheduler Optional scheduler borrowed during document preparation.
   * @return True when preparation completed, false when cancellation stopped work early.
   */
  [[nodiscard]] static bool prepareDocumentForRenderingInterruptibly(
      SVGDocument& document, bool verbose, ParseWarningSink& warningSink,
      const std::function<bool()>& shouldCancel, StylePassScheduler scheduler = {});

  /**
   * Prepare the document before a draw whose viewport depends on the prepared state, such as an
   * animated root `viewBox`. The changes stay pending, so the next drawing preparation reuses this
   * work and still redraws what changed.
   *
   * @param document Document to prepare.
   * @param warningSink Sink to collect warnings.
   * @param shouldCancel Optional cancellation callback polled during preparation.
   * @param scheduler Optional scheduler borrowed during document preparation.
   * @return True when preparation completed, false when cancellation stopped work early.
   */
  [[nodiscard]] static bool prepareDocumentAheadOfDrawInterruptibly(
      SVGDocument& document, ParseWarningSink& warningSink,
      const std::function<bool()>& shouldCancel, StylePassScheduler scheduler = {});
};

}  // namespace donner::svg
