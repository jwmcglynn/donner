#include "donner/svg/renderer/SubDocumentWarnings.h"

#include <algorithm>
#include <charconv>
#include <cstdint>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "donner/svg/components/SVGDocumentContext.h"
#include "donner/svg/renderer/ExternalUseStyleRetention.h"
#include "donner/svg/renderer/RenderingContext.h"

namespace donner::svg::details {

namespace {

bool ContainsSortedString(const std::vector<std::string>& sorted, const std::string& key) {
  return std::binary_search(sorted.begin(), sorted.end(), key);
}

void InsertSortedUniqueString(std::vector<std::string>& sorted, std::string key) {
  const auto it = std::lower_bound(sorted.begin(), sorted.end(), key);
  if (it == sorted.end() || *it != key) {
    sorted.insert(it, std::move(key));
  }
}

/**
 * Preparation warnings a sub-document has already delivered to a host sink. A child document is
 * prepared again for each external-use occurrence and each frame, and those preparations can repeat
 * the same warnings. Each warning, matched by its text and location, is delivered once per loaded
 * sub-document instead, so identical warnings without a location are merged.
 */
struct ReportedSubDocumentWarnings {
  std::vector<std::string> keys;
  /// Warnings dropped past the limit while the host sink was marked truncated for them, bounded
  /// like \ref keys. The host has received the truncation that stands for each of them.
  std::vector<std::string> droppedKeys;
  /// Whether the host sink was marked truncated for this sub-document's warnings.
  bool truncationReported = false;

  /// Whether the host received @p key, or the truncation that stands for it.
  bool received(const std::string& key) const {
    return ContainsSortedString(keys, key) || ContainsSortedString(droppedKeys, key);
  }

  /// Whether delivering @p key would only drop it, after the truncation it causes was reported,
  /// and that truncation was not already reported for it.
  bool dropsAfterTruncation(const std::string& key) const {
    return truncationReported && keys.size() >= ParseWarningSink::kMaximumWarnings &&
           !received(key);
  }
};

/**
 * Warnings a sub-document found while no collecting host sink was installed, held for the next
 * draw with one. A retained render tree is not prepared again, so it does not find them again.
 * Held warnings are matched like \ref ReportedSubDocumentWarnings and bounded by the sink's limits.
 * Present only while it holds a warning or a truncation mark.
 */
struct PendingSubDocumentWarnings {
  ParseWarningSink warnings;
  std::vector<std::string> keys;
  /// The sub-document's mutation revision when the warnings were found.
  std::uint64_t documentRevision = 0;
};

/// Marks a sub-document whose held warnings a mutation dropped, so the next draw with a collecting
/// host sink restyles it to find its current warnings.
struct RediscoverSubDocumentWarnings {};

/// The last warnings a preparation without a collecting host sink found, once each of them was
/// delivered or held, so finding exactly the same warnings again needs no matching or formatting.
struct HeldSubDocumentWarningBatch {
  std::vector<ParseDiagnostic> warnings;  //!< The batch's warnings, in order.
  bool truncated = false;                 //!< Whether the batch was truncated.

  /// Whether @p batch holds exactly these warnings and truncation.
  bool matches(const ParseWarningSink& batch) const {
    return truncated == batch.resourceLimitExceeded() && warnings == batch.warnings();
  }
};

void AppendSize(std::string& out, size_t value) {
  char buffer[24];
  const auto [ptr, ec] = std::to_chars(buffer, buffer + sizeof(buffer), value);
  if (ec == std::errc{}) {
    out.append(buffer, static_cast<size_t>(ptr - buffer));
  }
}

std::string SubDocumentWarningKey(const ParseDiagnostic& warning) {
  std::string key;
  if (warning.severity == DiagnosticSeverity::Warning) {
    key += "warning";
  } else if (warning.severity == DiagnosticSeverity::Error) {
    key += "error";
  } else {
    key += "unknown";
  }
  key += " at ";
  if (warning.range.start.lineInfo) {
    AppendSize(key, warning.range.start.lineInfo->line);
    key += ':';
    AppendSize(key, warning.range.start.lineInfo->offsetOnLine);
  } else if (warning.range.start.offset) {
    key += "0:";
    AppendSize(key, *warning.range.start.offset);
  } else {
    key += "<eos>";
  }
  key += ": ";
  key += std::string_view(warning.reason);
  return key;
}

std::uint64_t SubDocumentRevision(const Registry& registry) {
  return registry.ctx().get<components::SVGDocumentContext>().mutationRevision();
}

/// The held set @p pending points to, created for the current revision if there is none yet.
PendingSubDocumentWarnings& EnsureHeldWarnings(Registry& registry,
                                               PendingSubDocumentWarnings*& pending) {
  if (pending == nullptr) {
    PendingSubDocumentWarnings fresh;
    fresh.documentRevision = SubDocumentRevision(registry);
    pending = &registry.ctx().insert_or_assign(std::move(fresh));
  }
  return *pending;
}

/**
 * Hold @p warning unless it was already delivered or held, or delivering it would only drop it,
 * creating the held set on first use.
 *
 * @return True when @p warning is new but delivering it would only drop it.
 */
bool HoldSubDocumentWarning(Registry& registry, const ReportedSubDocumentWarnings* reported,
                            PendingSubDocumentWarnings*& pending, const ParseDiagnostic& warning) {
  std::string key = SubDocumentWarningKey(warning);
  if (reported != nullptr && reported->dropsAfterTruncation(key)) {
    return true;
  }
  if ((reported != nullptr && reported->received(key)) ||
      (pending != nullptr && ContainsSortedString(pending->keys, key))) {
    return false;
  }
  PendingSubDocumentWarnings& held = EnsureHeldWarnings(registry, pending);
  const std::size_t count = held.warnings.warnings().size();
  held.warnings.add(ParseDiagnostic(warning));
  if (held.warnings.warnings().size() > count) {
    InsertSortedUniqueString(held.keys, std::move(key));
  }
  return false;
}

/**
 * Hold each of @p warnings with \ref HoldSubDocumentWarning until the held set is truncated.
 *
 * @return True when one of @p warnings is new but delivering it would only drop it.
 */
bool HoldEachSubDocumentWarning(Registry& registry, const ReportedSubDocumentWarnings* reported,
                                PendingSubDocumentWarnings*& pending,
                                const ParseWarningSink& warnings) {
  bool dropsNewWarning = false;
  for (const ParseDiagnostic& warning : warnings.warnings()) {
    if (pending != nullptr && pending->warnings.resourceLimitExceeded()) {
      break;
    }
    dropsNewWarning |= HoldSubDocumentWarning(registry, reported, pending, warning);
  }
  return dropsNewWarning;
}

}  // namespace

void DropStaleSubDocumentWarnings(Registry& registry) {
  const auto* pending = registry.ctx().find<PendingSubDocumentWarnings>();
  if (pending == nullptr || pending->documentRevision == SubDocumentRevision(registry)) {
    return;
  }
  registry.ctx().erase<PendingSubDocumentWarnings>();
  registry.ctx().erase<HeldSubDocumentWarningBatch>();
  registry.ctx().insert_or_assign(RediscoverSubDocumentWarnings{});
  components::ForgetMissingFallbackFontReport(registry);
}

void ReportSubDocumentWarnings(Registry& registry, const ParseWarningSink& warnings,
                               ParseWarningSink& hostSink) {
  auto& reported = registry.ctx().emplace<ReportedSubDocumentWarnings>();
  bool truncated = warnings.resourceLimitExceeded();
  for (const ParseDiagnostic& warning : warnings.warnings()) {
    std::string key = SubDocumentWarningKey(warning);
    if (ContainsSortedString(reported.keys, key)) {
      continue;
    }
    if (reported.keys.size() >= ParseWarningSink::kMaximumWarnings) {
      truncated = true;
      if (reported.droppedKeys.size() < ParseWarningSink::kMaximumWarnings) {
        InsertSortedUniqueString(reported.droppedKeys, std::move(key));
      }
      continue;
    }
    InsertSortedUniqueString(reported.keys, std::move(key));
    hostSink.add(ParseDiagnostic(warning));
  }
  if (truncated) {
    hostSink.markResourceLimitExceeded();
    reported.truncationReported = true;
  }
}

void HoldSubDocumentWarnings(Registry& registry, const ParseWarningSink& warnings) {
  if (!warnings.hasWarnings() && !warnings.resourceLimitExceeded()) {
    return;
  }
  DropStaleSubDocumentWarnings(registry);
  const auto* last = registry.ctx().find<HeldSubDocumentWarningBatch>();
  if (last != nullptr && last->matches(warnings)) {
    return;
  }
  const auto* reported = registry.ctx().find<ReportedSubDocumentWarnings>();
  auto* pending = registry.ctx().find<PendingSubDocumentWarnings>();
  const bool dropsNewWarning = HoldEachSubDocumentWarning(registry, reported, pending, warnings);
  // A truncation the host already received is held again only when this batch found a warning it
  // has not received, which the next collecting sink would otherwise look complete without.
  const bool truncationDelivered = reported != nullptr && reported->truncationReported;
  if ((warnings.resourceLimitExceeded() && !truncationDelivered) || dropsNewWarning) {
    EnsureHeldWarnings(registry, pending).warnings.markResourceLimitExceeded();
  }
  registry.ctx().insert_or_assign(HeldSubDocumentWarningBatch{
      .warnings = warnings.warnings(), .truncated = warnings.resourceLimitExceeded()});
}

void DeliverHeldSubDocumentWarnings(Registry& registry, ParseWarningSink& hostSink) {
  if (registry.ctx().erase<RediscoverSubDocumentWarnings>()) {
    components::ExternalUseStyleRetention::ScheduleFullRestyle(registry);
  }
  if (auto* pending = registry.ctx().find<PendingSubDocumentWarnings>()) {
    const PendingSubDocumentWarnings held = std::move(*pending);
    registry.ctx().erase<PendingSubDocumentWarnings>();
    ReportSubDocumentWarnings(registry, held.warnings, hostSink);
  }
}

}  // namespace donner::svg::details
