/// @file
/// CSS cascade benchmark: style time and style work for document loads, single-element edits,
/// stylesheet keystrokes and synthetic element-by-rule scaling.
///
/// Usage:
/// ```
/// bazel run -c opt //donner/benchmarks:css_cascade_perf_bench -- \
///     [--mode=all|load|edits|style-edits|keystrokes|scaling] [--no-renderer] [--workers=0..32 with
///     --mode=load
///     --no-renderer]
/// ```
///
/// Load cases parse the document afresh for each of 9 repetitions; edit cases warm both alternating
/// values and then measure 18 edits on one loaded document; keystroke cases apply 20 source edits
/// and discard the first two. An edit that alternates between two documents with different work,
/// such as appending and removing a rule, prints one line per direction from its alternate
/// repetitions. Each line has the median, minimum and maximum of every timing and the exact style
/// work counted by the style system for one repetition; the run fails if repetitions of a line
/// differ in work. "style" is the time inside the outermost style computation calls of the
/// null-renderer frame. For serial-only timings, pin to one idle core. A four-worker run needs at
/// least four available cores.

#include <algorithm>
#include <charconv>
#include <cinttypes>
#include <cstdio>
#include <fstream>
#include <iterator>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "donner/base/tasks/TaskScheduler.h"
#include "donner/benchmarks/CssCascadeScenes.h"

namespace {

using donner::benchmarks::CascadeEdit;
using donner::benchmarks::CascadeEditTarget;
using donner::benchmarks::CascadeKeystroke;
using donner::benchmarks::CascadeMeasurement;
using donner::benchmarks::CascadeRepetitions;
using donner::benchmarks::CascadeRuleKind;
using donner::benchmarks::kEditRepetitions;
using donner::benchmarks::kKeystrokeRepetitions;
using donner::benchmarks::kLoadRepetitions;
using donner::benchmarks::MakeGroupedRectsDocument;
using donner::benchmarks::MakeUseInstancesDocument;
using donner::benchmarks::OneDirection;
using donner::benchmarks::RecordedRepetitions;
using donner::benchmarks::TimingSummary;

std::optional<std::string> ReadFile(const std::string& path) {
  std::ifstream file(path, std::ios::binary);
  if (!file) {
    return std::nullopt;
  }
  return std::string(std::istreambuf_iterator<char>(file), std::istreambuf_iterator<char>());
}

void PrintTiming(const char* name, const TimingSummary& timing) {
  std::printf(" %s_ms=%.3f %s_min_ms=%.3f %s_max_ms=%.3f", name, timing.medianMs, name,
              timing.minMs, name, timing.maxMs);
}

/// Print one case; returns false when the case could not be measured or its recorded repetitions
/// did different work.
bool PrintResult(std::string_view kind, std::string_view name,
                 const std::optional<CascadeMeasurement>& measurement, const char* setupName) {
  if (!measurement) {
    std::fprintf(stderr, "case %.*s could not be measured\n", static_cast<int>(name.size()),
                 name.data());
    return false;
  }
  const auto& counters = measurement->counters;
  std::printf("RESULT kind=%.*s case=\"%.*s\" samples=%zu", static_cast<int>(kind.size()),
              kind.data(), static_cast<int>(name.size()), name.data(),
              measurement->nullFrame.samples);
  PrintTiming(setupName, measurement->setup);
  PrintTiming("null_frame", measurement->nullFrame);
  PrintTiming("style", measurement->style);
  if (measurement->rendererFrame) {
    PrintTiming("renderer_frame", *measurement->rendererFrame);
  }
  if (measurement->renderWork) {
    const auto& work = *measurement->renderWork;
    std::printf(" full_rebuilds=%" PRIu64 " retained_updates=%" PRIu64
                " shadow_tree_teardowns=%" PRIu64,
                work.fullRebuilds, work.retainedUpdates, work.shadowTreeTeardowns);
  }
  const auto& scheduled = measurement->scheduled;
  std::printf(" scheduled_passes=%" PRIu64 " admitted_tasks=%" PRIu64 " abandoned_passes=%" PRIu64
              " replayed_traces=%" PRIu64 " canonical_hit_reuses=%" PRIu64,
              scheduled.passes, scheduled.admittedTasks, scheduled.abandoned, scheduled.replayed,
              scheduled.priorHits);
  std::printf(" elements_cascaded=%" PRIu64 " rules_tested=%" PRIu64 " rules_matched=%" PRIu64
              " declarations_applied=%" PRIu64 " full_clears=%" PRIu64 " budget_rejections=%" PRIu64
              " registry_copies=%" PRIu64 " matched_properties_cache_hits=%" PRIu64
              " matched_properties_cache_misses=%" PRIu64
              " matched_properties_cache_uncacheable=%" PRIu64
              " declaration_parses_skipped=%" PRIu64 " ancestor_filter_rejections=%" PRIu64
              " ancestor_filter_false_positives=%" PRIu64 " ancestor_filter_saturations=%" PRIu64
              " ancestor_filter_key_limits=%" PRIu64
              " distinct_computed_style_records=%zu counters_stable=%s\n",
              counters.elementsCascaded, counters.rulesTested, counters.rulesMatched,
              counters.declarationsApplied, counters.fullClears, counters.budgetRejections,
              counters.registryCopies, counters.matchedPropertiesCacheHits,
              counters.matchedPropertiesCacheMisses, counters.matchedPropertiesCacheUncacheable,
              counters.declarationParsesSkipped, counters.ancestorFilterRejections,
              counters.ancestorFilterFalsePositives, counters.ancestorFilterSaturations,
              counters.ancestorFilterKeyLimits, measurement->distinctComputedStyleRecords,
              measurement->countersStable ? "yes" : "no");
  std::fflush(stdout);
  return measurement->countersStable;
}

struct Document {
  std::string name;
  std::string source;
};

/// Documents the cases run against.
struct Documents {
  Document splash;
  Document icons;
  Document tiger;
  Document synthetic;
};

struct Options {
  std::string mode = "all";
  bool withRenderer = true;
  std::optional<std::size_t> workers;
};

std::optional<std::size_t> ParseWorkerCount(std::string_view value) {
  std::size_t width = 0;
  const auto [end, error] = std::from_chars(value.data(), value.data() + value.size(), width);
  if (error != std::errc{} || end != value.data() + value.size() || width > 32) {
    return std::nullopt;
  }
  return width;
}

std::optional<Options> ParseOptions(int argc, char* argv[]) {
  Options options;
  for (int i = 1; i < argc; ++i) {
    const std::string_view arg(argv[i]);
    if (arg.starts_with("--mode=")) {
      options.mode = std::string(arg.substr(7));
      constexpr std::string_view kModes[] = {"all",         "load",       "edits",
                                             "style-edits", "keystrokes", "scaling"};
      if (std::find(std::begin(kModes), std::end(kModes), options.mode) == std::end(kModes)) {
        return std::nullopt;
      }
    } else if (arg.starts_with("--workers=")) {
      options.workers = ParseWorkerCount(arg.substr(10));
      if (!options.workers) {
        return std::nullopt;
      }
    } else if (arg == "--no-renderer") {
      options.withRenderer = false;
    } else {
      return std::nullopt;
    }
  }
  if (options.workers && (options.mode != "load" || options.withRenderer)) {
    return std::nullopt;
  }
  return options;
}

/// Read a workspace-relative document, named after its file.
std::optional<Document> ReadDocument(std::string_view path) {
  const std::string pathString(path);
  std::optional<std::string> source = ReadFile(pathString);
  if (!source) {
    std::fprintf(stderr, "unable to read %s; run from the repository root or with bazel run\n",
                 pathString.c_str());
    return std::nullopt;
  }
  return Document{pathString.substr(pathString.rfind('/') + 1), std::move(*source)};
}

std::optional<Documents> LoadDocuments() {
  std::optional<Document> splash = ReadDocument(donner::benchmarks::kSplashPath);
  std::optional<Document> icons = ReadDocument(donner::benchmarks::kBootstrapIconsPath);
  std::optional<Document> tiger = ReadDocument(donner::benchmarks::kTigerPath);
  if (!splash || !icons || !tiger) {
    return std::nullopt;
  }
  return Documents{std::move(*splash), std::move(*icons), std::move(*tiger),
                   Document{"synthetic 2000 elements x 200 mixed rules",
                            donner::benchmarks::MakeSyntheticDocument()}};
}

bool RunLoadCases(const Documents& documents, bool withRenderer,
                  donner::tasks::TaskScheduler* scheduler) {
  const Document generated[] = {
      {"synthetic 200 use x 20 symbol rects, 20 rules", MakeUseInstancesDocument(200, 20, 20)},
      {"synthetic 1000 elements x 100 descendant rules",
       MakeGroupedRectsDocument(1000, 100, CascadeRuleKind::Descendant)},
  };
  bool ok = true;
  for (const Document* document : {&documents.splash, &documents.icons, &documents.tiger,
                                   &documents.synthetic, &generated[0], &generated[1]}) {
    ok &= PrintResult(
        "load", document->name,
        MeasureCascadeLoad(document->source, kLoadRepetitions, withRenderer, false, scheduler),
        "parse");
  }
  return ok;
}

/// One reported edit: the edit and the repetitions whose frames it reports.
struct EditRow {
  CascadeEdit edit;
  const char* name;
  CascadeRepetitions repetitions;
};

bool RunEditCases(const Documents& documents, bool withRenderer) {
  const EditRow kSymmetricRows[] = {
      {CascadeEdit::Class, "class", kEditRepetitions},
      {CascadeEdit::Fill, "fill", kEditRepetitions},
      {CascadeEdit::Style, "style", kEditRepetitions},
  };
  const EditRow kStylesheetRows[] = {
      {CascadeEdit::AppendRule, "append rule",
       OneDirection(kEditRepetitions, RecordedRepetitions::Odd)},
      {CascadeEdit::AppendRule, "remove appended rule",
       OneDirection(kEditRepetitions, RecordedRepetitions::Even)},
  };
  struct EditCase {
    const Document* document;
    CascadeEditTarget target;
    bool stylesheetEdits;
  };
  const EditCase cases[] = {
      {&documents.splash, donner::benchmarks::SplashEditTarget(), true},
      {&documents.synthetic, donner::benchmarks::SyntheticEditTarget(), true},
      {&documents.icons, donner::benchmarks::BootstrapIconsEditTarget(), false},
  };
  bool ok = true;
  for (const EditCase& editCase : cases) {
    std::vector<EditRow> rows(std::begin(kSymmetricRows), std::end(kSymmetricRows));
    if (editCase.stylesheetEdits) {
      rows.insert(rows.end(), std::begin(kStylesheetRows), std::end(kStylesheetRows));
    }
    for (const EditRow& row : rows) {
      ok &= PrintResult("edit", editCase.document->name + ", " + row.name,
                        MeasureCascadeEdit(editCase.document->source, editCase.target, row.edit,
                                           row.repetitions, withRenderer),
                        "edit");
    }
  }
  return ok;
}

bool RunKeystrokeCases(const Documents& documents, bool withRenderer) {
  constexpr CascadeRepetitions kForward =
      OneDirection(kKeystrokeRepetitions, RecordedRepetitions::Even);
  constexpr CascadeRepetitions kUndo =
      OneDirection(kKeystrokeRepetitions, RecordedRepetitions::Odd);
  struct KeystrokeRow {
    CascadeKeystroke keystroke;
    const char* name;
    CascadeRepetitions repetitions;
  };
  constexpr KeystrokeRow kRows[] = {
      {CascadeKeystroke::DeclarationValue, "style declaration value", kKeystrokeRepetitions},
      {CascadeKeystroke::Selector, "style selector, letter inserted", kForward},
      {CascadeKeystroke::Selector, "style selector, letter deleted", kUndo},
      {CascadeKeystroke::ClosingBrace, "style closing brace deleted", kForward},
      {CascadeKeystroke::ClosingBrace, "style closing brace restored", kUndo},
      {CascadeKeystroke::ClassAttribute, "class attribute, letter inserted", kForward},
      {CascadeKeystroke::ClassAttribute, "class attribute, letter deleted", kUndo},
  };
  bool ok = true;
  for (const KeystrokeRow& row : kRows) {
    ok &= PrintResult("keystroke", documents.splash.name + ", " + row.name,
                      MeasureCascadeKeystroke(documents.splash.source, row.keystroke,
                                              row.repetitions, withRenderer),
                      "source_edit");
  }
  return ok;
}

bool RunStyleEdits(const Documents& documents, bool withRenderer) {
  using donner::benchmarks::StyleEditScenario;
  const std::string sharedUse = donner::benchmarks::MakeSharedUseEditDocument();
  struct Case {
    std::string_view name;
    std::string_view source;
    StyleEditScenario scenario;
  };
  const Case cases[] = {
      {"splash #Shine_glow class", documents.splash.source, StyleEditScenario::SplashClass},
      {"splash solid inline fill", documents.splash.source, StyleEditScenario::SplashSolid},
      {"bootstrap icons sprite class", documents.icons.source, StyleEditScenario::SpriteClass},
      {"bootstrap icons preview fill", documents.icons.source, StyleEditScenario::SpriteFill},
      {"32 shared use copies class", sharedUse, StyleEditScenario::SharedUseClass},
  };
  bool ok = true;
  for (const Case& scenario : cases) {
    for (const bool undo : {false, true}) {
      const auto direction = undo ? RecordedRepetitions::Odd : RecordedRepetitions::Even;
      const auto repetitions = OneDirection(kEditRepetitions, direction);
      const std::string name = std::string(scenario.name) + (undo ? ", undo" : ", forward");
      ok &= PrintResult(
          "style-edit", name,
          MeasureStyleEdit(scenario.source, scenario.scenario, repetitions, withRenderer), "edit");
    }
  }
  return ok;
}

bool RunScalingCases() {
  struct ScalingCase {
    const char* kindName;
    CascadeRuleKind kind;
    int elements;
    int rules;
  };
  std::vector<ScalingCase> cases;
  for (const int elements : {1000, 4000}) {
    for (const int rules : {0, 10, 100, 1000}) {
      cases.push_back({"mixed", CascadeRuleKind::Mixed, elements, rules});
    }
  }
  cases.push_back({"class", CascadeRuleKind::Class, 1000, 1000});
  cases.push_back({"descendant", CascadeRuleKind::Descendant, 1000, 1000});
  cases.push_back({"type", CascadeRuleKind::Type, 1000, 1000});
  cases.push_back({"attribute", CascadeRuleKind::Attribute, 1000, 1000});
  bool ok = true;
  for (const ScalingCase& scaling : cases) {
    const std::string name = "grouped rects " + std::to_string(scaling.elements) + " x " +
                             std::to_string(scaling.rules) + " " + scaling.kindName;
    ok &= PrintResult(
        "scaling", name,
        MeasureCascadeLoad(MakeGroupedRectsDocument(scaling.elements, scaling.rules, scaling.kind),
                           kLoadRepetitions, /*withRenderer=*/false),
        "parse");
  }
  return ok;
}

}  // namespace

int main(int argc, char* argv[]) {
  const std::optional<Options> options = ParseOptions(argc, argv);
  if (!options) {
    std::fprintf(
        stderr,
        "usage: css_cascade_perf_bench [--mode=all|load|edits|style-edits|keystrokes|scaling] "
        "[--no-renderer] [--workers=0..32 with --mode=load --no-renderer]\n");
    return 2;
  }
  const std::optional<Documents> documents = LoadDocuments();
  if (!documents) {
    return 2;
  }
  const auto runs = [&](std::string_view mode) {
    return options->mode == "all" || options->mode == mode;
  };
  bool ok = true;
  if (runs("load")) {
    std::unique_ptr<donner::tasks::TaskScheduler> scheduler;
    if (options->workers) {
      scheduler = std::make_unique<donner::tasks::TaskScheduler>(
          donner::tasks::TaskSchedulerOptions{.workerCount = *options->workers});
    }
    ok &= RunLoadCases(*documents, options->withRenderer, scheduler.get());
  }
  if (runs("edits")) {
    ok &= RunEditCases(*documents, options->withRenderer);
  }
  if (options->mode == "style-edits") {
    ok &= RunStyleEdits(*documents, options->withRenderer);
  }
  if (runs("keystrokes")) {
    ok &= RunKeystrokeCases(*documents, options->withRenderer);
  }
  if (runs("scaling")) {
    ok &= RunScalingCases();
  }
  return ok ? 0 : 1;
}
