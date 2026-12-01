#include "donner/editor/LayerInspectorDiagnostics.h"

#include <charconv>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <fstream>
#include <string>
#include <string_view>

#include "donner/editor/DocumentSave.h"

namespace donner::editor {
namespace {

bool SameSize(const Vector2i& lhs, const Vector2i& rhs) {
  return lhs.x == rhs.x && lhs.y == rhs.y;
}

void AppendInt(std::string& out, std::int64_t value) {
  char buffer[24];
  const auto [ptr, ec] = std::to_chars(buffer, buffer + sizeof(buffer), value);
  if (ec == std::errc{}) {
    out.append(buffer, static_cast<std::size_t>(ptr - buffer));
  }
}

void AppendUint(std::string& out, std::uint64_t value) {
  char buffer[24];
  const auto [ptr, ec] = std::to_chars(buffer, buffer + sizeof(buffer), value);
  if (ec == std::errc{}) {
    out.append(buffer, static_cast<std::size_t>(ptr - buffer));
  }
}

void WriteQuotedJsonString(std::string& out, std::string_view value) {
  out += '"';
  for (const char c : value) {
    switch (c) {
      case '"': out += "\\\""; break;
      case '\\': out += "\\\\"; break;
      case '\b': out += "\\b"; break;
      case '\f': out += "\\f"; break;
      case '\n': out += "\\n"; break;
      case '\r': out += "\\r"; break;
      case '\t': out += "\\t"; break;
      default:
        if (static_cast<unsigned char>(c) < 0x20) {
          char buffer[8];
          std::snprintf(buffer, sizeof(buffer), "\\u%04x", static_cast<unsigned>(c));
          out += buffer;
        } else {
          out += c;
        }
        break;
    }
  }
  out += '"';
}

void WriteJsonNumber(std::string& out, double value) {
  if (!std::isfinite(value)) {
    out += "null";
    return;
  }
  char buffer[384];
  const auto [ptr, ec] =
      std::to_chars(buffer, buffer + sizeof(buffer), value, std::chars_format::fixed, 3);
  if (ec == std::errc{}) {
    out.append(buffer, static_cast<std::size_t>(ptr - buffer));
  } else {
    out += "null";
  }
}

void WriteVector2i(std::string& out, const Vector2i& value) {
  out += '[';
  AppendInt(out, value.x);
  out += ',';
  AppendInt(out, value.y);
  out += ']';
}

void WriteVector2d(std::string& out, const Vector2d& value) {
  out += '[';
  WriteJsonNumber(out, value.x);
  out += ',';
  WriteJsonNumber(out, value.y);
  out += ']';
}

void WriteBox2d(std::string& out, const Box2d& value) {
  out += "{\"tl\":";
  WriteVector2d(out, value.topLeft);
  out += ",\"br\":";
  WriteVector2d(out, value.bottomRight);
  out += ",\"size\":";
  WriteVector2d(out, value.size());
  out += '}';
}

const char* CanvasFreshnessName(CanvasFreshness freshness) {
  switch (freshness) {
    case CanvasFreshness::Current: return "current";
    case CanvasFreshness::CommitStalled: return "commit_stalled";
    case CanvasFreshness::CompositorBehind: return "compositor_behind";
  }
  return "unknown";
}

const char* TileKindName(svg::compositor::CompositorController::CompositeTileSnapshot::Kind kind) {
  using Kind = svg::compositor::CompositorController::CompositeTileSnapshot::Kind;
  switch (kind) {
    case Kind::Background: return "background";
    case Kind::Foreground: return "foreground";
    case Kind::Segment: return "segment";
    case Kind::Layer: return "layer";
  }
  return "unknown";
}

const char* TileModeName(const svg::compositor::CompositorController::CompositeTileSnapshot& tile) {
  using Kind = svg::compositor::CompositorController::CompositeTileSnapshot::Kind;
  if (tile.kind == Kind::Segment && tile.immediate) {
    return "immediate";
  }
  return "cached";
}

const char* TileDecisionReason(
    const svg::compositor::CompositorController::CompositeTileSnapshot& tile) {
  if (tile.demotedDynamicImmediate) {
    return "demoted_dynamic";
  }
  if (tile.staticHeuristicImmediate) {
    return "static_heuristic";
  }
  if (tile.dynamicHeuristicImmediate) {
    return "dynamic_timing";
  }
  if (tile.hasExpensiveEffect) {
    return "expensive_effect";
  }
  if (!tile.visible && tile.estimatedDrawOps > 0) {
    return "not_visible";
  }
  return "cached";
}

bool TileOverBudget(const svg::compositor::CompositorController::CompositeTileSnapshot& tile) {
  return tile.immediateBudgetMs > 0.0 && tile.lastRasterizeMs > tile.immediateBudgetMs;
}

const char* TileTelemetrySignal(
    const svg::compositor::CompositorController::CompositeTileSnapshot& tile) {
  using Kind = svg::compositor::CompositorController::CompositeTileSnapshot::Kind;
  if (tile.kind == Kind::Segment && tile.immediate && TileOverBudget(tile)) {
    return "over_budget_immediate";
  }
  if (tile.demotedDynamicImmediate) {
    return "demoted_dynamic";
  }
  if (tile.kind == Kind::Segment && !tile.immediate && tile.visible && !tile.hasExpensiveEffect &&
      tile.estimatedDrawOps > 0 && tile.immediateBudgetMs > 0.0 &&
      tile.lastRasterizeMs <= tile.immediateBudgetMs) {
    return "cached_fast_candidate";
  }
  return "normal";
}

struct TelemetrySummary {
  int tileCount = 0;
  int segmentCount = 0;
  int layerCount = 0;
  int immediateCount = 0;
  int cachedCount = 0;
  int staticImmediateCount = 0;
  int dynamicImmediateCount = 0;
  int demotedDynamicCount = 0;
  int overBudgetImmediateCount = 0;
  int overBudgetCachedCount = 0;
};

TelemetrySummary SummarizeTelemetryTiles(
    std::span<const svg::compositor::CompositorController::CompositeTileSnapshot> tiles) {
  using Kind = svg::compositor::CompositorController::CompositeTileSnapshot::Kind;
  TelemetrySummary summary;
  summary.tileCount = static_cast<int>(tiles.size());
  for (const auto& tile : tiles) {
    if (tile.kind == Kind::Segment) {
      ++summary.segmentCount;
    } else if (tile.kind == Kind::Layer) {
      ++summary.layerCount;
    }

    const bool immediateSegment = tile.kind == Kind::Segment && tile.immediate;
    if (immediateSegment) {
      ++summary.immediateCount;
    } else if (tile.kind == Kind::Segment || tile.kind == Kind::Layer) {
      ++summary.cachedCount;
    }

    if (tile.staticHeuristicImmediate) {
      ++summary.staticImmediateCount;
    }
    if (tile.dynamicHeuristicImmediate) {
      ++summary.dynamicImmediateCount;
    }
    if (tile.demotedDynamicImmediate) {
      ++summary.demotedDynamicCount;
    }
    if (TileOverBudget(tile)) {
      if (immediateSegment) {
        ++summary.overBudgetImmediateCount;
      } else if (tile.kind == Kind::Segment || tile.kind == Kind::Layer) {
        ++summary.overBudgetCachedCount;
      }
    }
  }
  return summary;
}

void WriteTelemetryTileObject(
    std::string& out, const svg::compositor::CompositorController::CompositeTileSnapshot& tile) {
  out += "{\"id\":";
  WriteQuotedJsonString(out, tile.id);
  out += ",\"kind\":";
  WriteQuotedJsonString(out, TileKindName(tile.kind));
  out += ",\"label\":";
  WriteQuotedJsonString(out, tile.label);
  out += ",\"span\":";
  WriteQuotedJsonString(out, tile.spanRangeLabel);
  out += ",\"mode\":";
  WriteQuotedJsonString(out, TileModeName(tile));
  out += ",\"reason\":";
  WriteQuotedJsonString(out, TileDecisionReason(tile));
  out += ",\"signal\":";
  WriteQuotedJsonString(out, TileTelemetrySignal(tile));
  out += ",\"over_budget\":";
  out += TileOverBudget(tile) ? "true" : "false";
  out += ",\"last_ms\":";
  WriteJsonNumber(out, tile.lastRasterizeMs);
  out += ",\"budget_ms\":";
  WriteJsonNumber(out, tile.immediateBudgetMs);
  out += ",\"budget_charge_ms\":";
  WriteJsonNumber(out, tile.immediateBudgetChargeMs);
  out += ",\"bitmap_dims\":";
  WriteVector2i(out, tile.bitmapDims);
  out += ",\"generation\":";
  AppendUint(out, tile.generation);
  out += ",\"visible\":";
  out += tile.visible ? "true" : "false";
  out += ",\"bounds\":";
  WriteBox2d(out, tile.boundsCanvas);
  out += ",\"draw_ops\":";
  AppendUint(out, tile.estimatedDrawOps);
  out += ",\"path_verbs\":";
  AppendUint(out, tile.estimatedPathVerbs);
  out += ",\"expensive_effect\":";
  out += tile.hasExpensiveEffect ? "true" : "false";
  out += ",\"retained_bytes\":";
  AppendUint(out, tile.estimatedRetainedBytes);
  out += ",\"redraw_cost\":";
  WriteJsonNumber(out, tile.estimatedRedrawCost);
  out += ",\"cache_overhead_cost\":";
  WriteJsonNumber(out, tile.estimatedCacheOverheadCost);
  out += '}';
}

void WriteTelemetryContextObject(std::string& out,
                                 const CompositorHeuristicTelemetryContext& context) {
  const CanvasFreshness freshness = ClassifyCanvasFreshness(
      context.viewportDesiredCanvas, context.documentCanvas, context.state.canvasSize);
  out += "{\"zoom\":";
  WriteJsonNumber(out, context.viewportZoom);
  out += ",\"dpr\":";
  WriteJsonNumber(out, context.viewportDpr);
  out += ",\"desired_canvas\":";
  WriteVector2i(out, context.viewportDesiredCanvas);
  out += ",\"document_canvas\":";
  WriteVector2i(out, context.documentCanvas);
  out += ",\"compositor_canvas\":";
  WriteVector2i(out, context.state.canvasSize);
  out += ",\"active_viewport_bounded\":";
  out += context.activeTilesViewportBounded ? "true" : "false";
  out += ",\"overview_infill\":";
  out += context.overviewInfillAvailable ? "true" : "false";
  out += ",\"active_output_canvas\":";
  WriteVector2i(out, context.activeOutputSizePx);
  out += ",\"overview_output_canvas\":";
  WriteVector2i(out, context.overviewOutputSizePx);
  out += ",\"active_raster_rect\":";
  WriteBox2d(out, context.activeRasterDocumentRect);
  out += ",\"overview_raster_rect\":";
  WriteBox2d(out, context.overviewRasterDocumentRect);
  out += ",\"freshness\":";
  WriteQuotedJsonString(out, CanvasFreshnessName(freshness));
  out += '}';
}

}  // namespace

CanvasFreshness ClassifyCanvasFreshness(const Vector2i& viewportDesiredCanvas,
                                        const Vector2i& documentCanvas,
                                        const Vector2i& compositorCanvas) {
  if (!SameSize(viewportDesiredCanvas, documentCanvas)) {
    return CanvasFreshness::CommitStalled;
  }
  if (!SameSize(documentCanvas, compositorCanvas)) {
    return CanvasFreshness::CompositorBehind;
  }
  return CanvasFreshness::Current;
}

std::string_view CanvasFreshnessStatusSuffix(CanvasFreshness freshness) {
  switch (freshness) {
    case CanvasFreshness::Current: return "";
    case CanvasFreshness::CommitStalled: return "  \u2190 commit stalled vs desired";
    case CanvasFreshness::CompositorBehind: return "  \u2190 compositor not yet re-rasterized";
  }
  return "";
}

std::string BuildCompositorHeuristicTelemetryJson(
    std::span<const svg::compositor::CompositorController::CompositeTileSnapshot> tiles,
    const CompositorHeuristicTelemetryContext& context) {
  const TelemetrySummary summary = SummarizeTelemetryTiles(tiles);

  std::string out = "{\"format\":\"donner-compositor-heuristics-v1\",\"viewport\":";
  WriteTelemetryContextObject(out, context);

  out += ",\"fast_path\":{\"fast\":";
  AppendUint(out, context.fastPath.fastPathFrames);
  out += ",\"slow_dirty\":";
  AppendUint(out, context.fastPath.slowPathFramesWithDirty);
  out += ",\"no_dirty\":";
  AppendUint(out, context.fastPath.noDirtyFrames);
  out += '}';

  out += ",\"render_stats\":{\"rnd_imm_ms\":";
  WriteJsonNumber(out, context.renderStats.immediateRasterizeMs);
  out += ",\"rnd_cache_ms\":";
  WriteJsonNumber(out, context.renderStats.cachedRasterizeMs);
  out += ",\"rnd_imm_tiles\":";
  AppendUint(out, context.renderStats.immediateTileCount);
  out += ",\"rnd_cache_tiles\":";
  AppendUint(out, context.renderStats.cachedTileCount);
  out += '}';

  out += ",\"summary\":{\"tiles\":";
  AppendInt(out, summary.tileCount);
  out += ",\"segments\":";
  AppendInt(out, summary.segmentCount);
  out += ",\"layers\":";
  AppendInt(out, summary.layerCount);
  out += ",\"immediate\":";
  AppendInt(out, summary.immediateCount);
  out += ",\"cached\":";
  AppendInt(out, summary.cachedCount);
  out += ",\"static_immediate\":";
  AppendInt(out, summary.staticImmediateCount);
  out += ",\"dynamic_immediate\":";
  AppendInt(out, summary.dynamicImmediateCount);
  out += ",\"demoted_dynamic\":";
  AppendInt(out, summary.demotedDynamicCount);
  out += ",\"over_budget_immediate\":";
  AppendInt(out, summary.overBudgetImmediateCount);
  out += ",\"over_budget_cached\":";
  AppendInt(out, summary.overBudgetCachedCount);
  out += '}';

  out += ",\"tiles\":[";
  bool first = true;
  for (const auto& tile : tiles) {
    if (!first) {
      out += ',';
    }
    first = false;

    WriteTelemetryTileObject(out, tile);
  }
  out += "]}\n";
  return out;
}

std::string BuildCompositorHeuristicTelemetrySampleJson(
    const svg::compositor::CompositorController::CompositeTileSnapshot& tile,
    const CompositorHeuristicTelemetryContext& context, std::uint64_t sequence) {
  std::string out = "{\"format\":\"donner-compositor-heuristic-sample-v1\",\"seq\":";
  AppendUint(out, sequence);
  out += ",\"viewport\":";
  WriteTelemetryContextObject(out, context);
  out += ",\"render_stats\":{\"rnd_imm_ms\":";
  WriteJsonNumber(out, context.renderStats.immediateRasterizeMs);
  out += ",\"rnd_cache_ms\":";
  WriteJsonNumber(out, context.renderStats.cachedRasterizeMs);
  out += ",\"rnd_imm_tiles\":";
  AppendUint(out, context.renderStats.immediateTileCount);
  out += ",\"rnd_cache_tiles\":";
  AppendUint(out, context.renderStats.cachedTileCount);
  out += "},\"tile\":";
  WriteTelemetryTileObject(out, tile);
  out += "}\n";
  return out;
}

bool AppendCompositorHeuristicTelemetry(std::string_view path, std::string_view json,
                                        std::string* error) {
  if (path.empty()) {
    if (error != nullptr) {
      *error = "telemetry path is empty";
    }
    return false;
  }

  const std::string pathString(path);
  std::ofstream output(pathString, std::ios::out | std::ios::app);
  if (!output.is_open()) {
    if (error != nullptr) {
      *error = "failed to open telemetry path: " + pathString;
    }
    return false;
  }

  output << json;
  output.flush();
  if (!output.good()) {
    if (error != nullptr) {
      *error = "failed to write telemetry path: " + pathString;
    }
    return false;
  }

  if (error != nullptr) {
    error->clear();
  }
  return true;
}

bool SaveCompositorHeuristicTelemetry(std::string_view path, std::string_view json,
                                      std::string* error,
                                      const CompositorTelemetryFileAccess& access) {
  if (!access.allowFileSystemActions) {
    if (error != nullptr) {
      *error = "diagnostic filesystem actions are disabled";
    }
    return false;
  }
  if (access.fixedOutputPath.has_value()) {
    path = *access.fixedOutputPath;
  }
  if (path.empty()) {
    if (error != nullptr) {
      *error = "telemetry path is empty";
    }
    return false;
  }

  const DocumentSaveResult result = SaveSourceToPath(std::string(path), json);
  if (!result.ok()) {
    if (error != nullptr) {
      *error = result.status == DocumentSaveStatus::OpenFailed
                   ? "failed to open telemetry path: " + std::string(path)
                   : result.message;
    }
    return false;
  }

  if (error != nullptr) {
    error->clear();
  }
  return true;
}

}  // namespace donner::editor
