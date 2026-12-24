#include "donner/svg/parser/TransformParser.h"

#include <algorithm>
#include <cmath>
#include <optional>

#include "donner/base/parser/details/ParserBase.h"

namespace donner::svg::parser {

namespace {

/**
 * Returns true if every component of \p destFromSource is finite.
 *
 * Each number is range-checked as it is parsed, but composing a list of transform functions can
 * still overflow, for example `scale(1e200) scale(1e200)`, and a later zero scale turns that
 * infinity into NaN.
 *
 * @param destFromSource Transform to check.
 */
bool IsFiniteTransform(const Transform2d& destFromSource) {
  return std::all_of(std::begin(destFromSource.data), std::end(destFromSource.data),
                     [](double value) { return std::isfinite(value); });
}

class TransformParserImpl : public donner::parser::ParserBase {
public:
  TransformParserImpl(std::string_view str) : ParserBase(str) {}

  /**
   * Parse the list.
   *
   * @param[out] outFunctions When non-null, receives each function in order.
   * @return The transform the list composes to, or an error.
   */
  ParseResult<Transform2d> parse(std::vector<TransformFunction>* outFunctions) {
    bool allowComma = false;
    Transform2d parentFromLocal;

    skipWhitespace();

    while (!remaining_.empty()) {
      if (allowComma) {
        skipCommaWhitespace();
      }

      const FileOffset functionStart = currentOffset();

      ParseResult<std::string_view> maybeFunc = readFunction();
      if (maybeFunc.hasError()) {
        return std::move(maybeFunc.error());
      }

      // Skip whitespace after function open paren, '('.
      skipWhitespace();

      ParseResult<TransformFunction> maybeFunction =
          readArguments(maybeFunc.result(), functionStart);
      if (maybeFunction.hasError()) {
        return std::move(maybeFunction.error());
      }

      // Each function applies before the ones to its left.
      const Transform2d localFromInner = maybeFunction.result().parentFromLocal();
      parentFromLocal = localFromInner * parentFromLocal;

      if (auto error = finishFunction(parentFromLocal, functionStart)) {
        return std::move(error.value());
      }
      if (outFunctions != nullptr) {
        outFunctions->push_back(maybeFunction.result());
      }
      allowComma = true;
    }

    return parentFromLocal;
  }

private:
  /**
   * Reads the arguments of a transform function, up to but not including the closing ')'.
   *
   * @param func Name of the function.
   * @param functionStart Offset of the start of this function, for the error range.
   */
  ParseResult<TransformFunction> readArguments(std::string_view func,
                                               const FileOffset& functionStart) {
    if (func == "matrix") {
      Transform2d parentFromLocal(Transform2d::uninitialized);
      if (auto error = readNumbers(parentFromLocal.data)) {
        return std::move(error.value());
      }

      return TransformFunction::Matrix(parentFromLocal);
    } else if (func == "translate") {
      // If only one parameter is provided, Ty is implicitly 0.0.
      return readOneOrTwoNumbers().map<TransformFunction>([](const OneOrTwoNumbers& numbers) {
        return TransformFunction::Translate(Vector2d(numbers.first, numbers.second.value_or(0.0)));
      });
    } else if (func == "scale") {
      // If only one parameter is provided, use Sx for both x and y.
      return readOneOrTwoNumbers().map<TransformFunction>([](const OneOrTwoNumbers& numbers) {
        return TransformFunction::Scale(
            Vector2d(numbers.first, numbers.second.value_or(numbers.first)));
      });
    } else if (func == "rotate") {
      return readRotate();
    } else if (func == "skewX") {
      return readNumber().map<TransformFunction>(
          [](double degrees) { return TransformFunction::SkewX(degrees); });
    } else if (func == "skewY") {
      return readNumber().map<TransformFunction>(
          [](double degrees) { return TransformFunction::SkewY(degrees); });
    }

    ParseDiagnostic err;
    err.reason = std::string("Unexpected function '").append(func) + "'";
    err.range = rangeFrom(functionStart.offset.value());
    return err;
  }

  /// Arguments of a function that takes a number and an optional second one.
  struct OneOrTwoNumbers {
    double first = 0.0;            //!< First argument.
    std::optional<double> second;  //!< Second argument, if provided.
  };

  ParseResult<OneOrTwoNumbers> readOneOrTwoNumbers() {
    auto maybeFirst = readNumber();
    if (maybeFirst.hasError()) {
      return std::move(maybeFirst.error());
    }

    OneOrTwoNumbers result{maybeFirst.result(), std::nullopt};
    skipWhitespace();
    if (!remaining_.starts_with(')')) {
      skipCommaWhitespace();

      auto maybeSecond = readNumber();
      if (maybeSecond.hasError()) {
        return std::move(maybeSecond.error());
      }
      result.second = maybeSecond.result();
    }
    return result;
  }

  /// Reads the 1 or 3 arguments of `rotate()`. If 3 are provided the last two are cx and cy.
  ParseResult<TransformFunction> readRotate() {
    auto maybeRotationDegrees = readNumber();
    if (maybeRotationDegrees.hasError()) {
      return std::move(maybeRotationDegrees.error());
    }

    skipWhitespace();
    if (remaining_.starts_with(')')) {
      return TransformFunction::Rotate(maybeRotationDegrees.result());
    }

    skipCommaWhitespace();

    double center[2];
    if (auto error = readNumbers(center)) {
      return std::move(error.value());
    }
    return TransformFunction::Rotate(maybeRotationDegrees.result(), Vector2d(center[0], center[1]));
  }

  /**
   * Finishes a transform function: checks that the transform composed so far is finite, then
   * consumes the ')' that ends the function, with the whitespace around it.
   *
   * @param destFromSource Transform composed up to and including this function.
   * @param functionStart Offset of the start of this function, for the error range.
   * @return An error if the transform is not finite or the next character is not ')'.
   */
  std::optional<ParseDiagnostic> finishFunction(const Transform2d& destFromSource,
                                                const FileOffset& functionStart) {
    if (!IsFiniteTransform(destFromSource)) {
      ParseDiagnostic err;
      err.reason = "Transform out of range";
      err.range = rangeFrom(functionStart.offset.value());
      return err;
    }

    // Whitespace before closing ')'
    skipWhitespace();

    if (!remaining_.starts_with(')')) {
      ParseDiagnostic err;
      err.reason = "Expected ')'";
      err.range = currentRange(0, 1);
      return err;
    }

    remaining_.remove_prefix(1);
    skipWhitespace();
    return std::nullopt;
  }

  ParseResult<std::string_view> readFunction() {
    for (size_t i = 0; i < remaining_.size(); ++i) {
      if (remaining_[i] == '(') {
        std::string_view func = remaining_.substr(0, i);
        remaining_.remove_prefix(i + 1);
        return func;
      } else if (isWhitespace(remaining_[i])) {
        std::string_view func = take(i);

        // Skip whitespace between function name and '(', such as "matrix ("
        skipWhitespace();

        if (remaining_.starts_with('(')) {
          remaining_.remove_prefix(1);
          return func;
        } else {
          ParseDiagnostic err;
          err.reason = "Expected '(' after function name";
          err.range = currentRange(0, 1);
          return err;
        }
      }
    }

    ParseDiagnostic err;
    err.reason = "Unexpected end of string instead of transform function";
    err.range = {FileOffset::EndOfString(), FileOffset::EndOfString()};
    return err;
  }
};

}  // namespace

ParseResult<Transform2d> TransformParser::Parse(std::string_view str) {
  TransformParserImpl parser(str);
  return parser.parse(nullptr);
}

ParseResult<std::vector<TransformFunction>> TransformParser::ParseList(std::string_view str) {
  TransformParserImpl parser(str);
  std::vector<TransformFunction> functions;
  ParseResult<Transform2d> maybeParentFromLocal = parser.parse(&functions);
  if (maybeParentFromLocal.hasError()) {
    return std::move(maybeParentFromLocal.error());
  }
  return functions;
}

ParseResult<CssTransform> TransformParser::ParseCssTransform(std::string_view str) {
  TransformParserImpl parser(str);
  std::vector<TransformFunction> functions;
  return parser.parse(&functions).map<CssTransform>([&functions](const Transform2d& transform) {
    return functions.empty() ? CssTransform() : CssTransform(transform);
  });
}

}  // namespace donner::svg::parser
