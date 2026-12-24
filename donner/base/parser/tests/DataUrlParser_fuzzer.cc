#include <cstdlib>
#include <string>

#include "donner/base/parser/DataUrlParser.h"

namespace donner::parser {

/// Fuzzer entry point, see https://llvm.org/docs/LibFuzzer.html
///
/// Exercises data: URL parsing (base64 and percent-encoded payloads) and plain external URL
/// passthrough, both of which are reachable from untrusted SVG/CSS `url(...)` and `xlink:href`
/// attribute values.
extern "C" int LLVMFuzzerTestOneInput(const uint8_t* data, size_t size) {
  constexpr std::string_view kExternalUrlBudgetSeed = "EXTERNAL_URL_BUDGET\n";
  // NOLINTNEXTLINE: Allow reinterpret_cast
  const std::string_view buffer(reinterpret_cast<const char*>(data), size);

  if (buffer == kExternalUrlBudgetSeed) {
    const std::string oversized(DataUrlParser::kDefaultMaximumExternalUrlSize + 1, 'a');
    const auto oversizedResult = DataUrlParser::Parse(oversized);
    if (!std::holds_alternative<DataUrlParserError>(oversizedResult) ||
        std::get<DataUrlParserError>(oversizedResult) != DataUrlParserError::InputTooLarge) {
      std::abort();
    }
  }

  auto result = DataUrlParser::Parse(buffer);
  if (std::holds_alternative<DataUrlParser::Result>(result)) {
    const DataUrlParser::Result& parsed = std::get<DataUrlParser::Result>(result);
    if (parsed.kind == DataUrlParser::Result::Kind::Data) {
      if (!std::holds_alternative<std::vector<uint8_t>>(parsed.payload)) {
        std::abort();
      }
    } else {
      if (!std::holds_alternative<RcString>(parsed.payload)) {
        std::abort();
      }
    }
  }

  // A fragment never changes the data.
  constexpr std::string_view kFragment = "#,A";
  if (buffer.starts_with("data:") &&
      size + kFragment.size() <= DataUrlParser::kDefaultMaximumInputSize) {
    const auto withFragment = DataUrlParser::Parse(std::string(buffer).append(kFragment));
    if (withFragment.index() != result.index()) {
      std::abort();
    }
    if (const auto* parsed = std::get_if<DataUrlParser::Result>(&result);
        parsed && (std::get<DataUrlParser::Result>(withFragment).payload != parsed->payload ||
                   std::get<DataUrlParser::Result>(withFragment).mimeType != parsed->mimeType)) {
      std::abort();
    }
  }

  DataUrlParser::Options limitedOptions;
  limitedOptions.maximumInputSize = size / 2;
  auto limitedResult = DataUrlParser::Parse(buffer, limitedOptions);
  if (size > limitedOptions.maximumInputSize &&
      (!std::holds_alternative<DataUrlParserError>(limitedResult) ||
       std::get<DataUrlParserError>(limitedResult) != DataUrlParserError::InputTooLarge)) {
    std::abort();
  }

  return 0;
}

}  // namespace donner::parser
