#include "donner/base/DiagnosticRenderer.h"

#include <algorithm>
#include <string>

#include "donner/base/parser/LineOffsets.h"

namespace donner {

namespace {

/// ANSI escape codes for colorized output.
struct AnsiColors {
  static constexpr const char* kReset = "\033[0m";
  static constexpr const char* kBoldRed = "\033[1;31m";
  static constexpr const char* kBoldYellow = "\033[1;33m";
  static constexpr const char* kBoldWhite = "\033[1;37m";
  static constexpr const char* kBoldBlue = "\033[1;34m";
};

/// Get the content of the line at the given line number (1-indexed), using LineOffsets for proper
/// newline handling (\n, \r, \r\n).
std::string_view getLineContent(std::string_view source, const parser::LineOffsets& lineOffsets,
                                size_t line) {
  const size_t lineStart = lineOffsets.lineOffset(line);

  // Find the end of the line - look for any newline character.
  size_t lineEnd = lineStart;
  while (lineEnd < source.size() && source[lineEnd] != '\n' && source[lineEnd] != '\r') {
    ++lineEnd;
  }

  return source.substr(lineStart, lineEnd - lineStart);
}

/// Compute the number of decimal digits needed to display a line number.
int lineNumberWidth(size_t lineNumber) {
  int width = 1;
  while (lineNumber >= 10) {
    lineNumber /= 10;
    ++width;
  }
  return width;
}

void AppendAnsi(std::string& out, bool color, const char* code) {
  if (color) {
    out += code;
  }
}

const char* SeverityColor(DiagnosticSeverity severity) {
  return severity == DiagnosticSeverity::Error ? AnsiColors::kBoldRed : AnsiColors::kBoldYellow;
}

void AppendSeverityHeader(std::string& out, const ParseDiagnostic& diag, bool color) {
  AppendAnsi(out, color, SeverityColor(diag.severity));
  out += diag.severity == DiagnosticSeverity::Error ? "error" : "warning";
  AppendAnsi(out, color, AnsiColors::kBoldWhite);
  out += ": ";
  out.append(std::string_view(diag.reason));
  AppendAnsi(out, color, AnsiColors::kReset);
  out.push_back('\n');
}

size_t ComputeSpanWidth(const ParseDiagnostic& diag, size_t startOffset, size_t lineStartOffset,
                        size_t lineSize) {
  if (!diag.range.end.offset.has_value()) {
    return 1;
  }
  const size_t endOffset = diag.range.end.offset.value();
  if (endOffset <= startOffset) {
    return 1;
  }
  const size_t clampedEnd = std::min(endOffset, lineStartOffset + lineSize);
  return clampedEnd > startOffset ? clampedEnd - startOffset : 1;
}

void AppendSourceSnippet(std::string& out, std::string_view lineContent, size_t line, size_t column,
                         size_t spanWidth, const ParseDiagnostic& diag, bool color) {
  const auto gutterSpaces = static_cast<size_t>(lineNumberWidth(line) + 1);

  AppendAnsi(out, color, AnsiColors::kBoldBlue);
  out.append(gutterSpaces, ' ');
  out.push_back('|');
  AppendAnsi(out, color, AnsiColors::kReset);
  out.push_back('\n');

  AppendAnsi(out, color, AnsiColors::kBoldBlue);
  out.push_back(' ');
  out += std::to_string(line);
  out += " | ";
  AppendAnsi(out, color, AnsiColors::kReset);
  out.append(lineContent);
  out.push_back('\n');

  AppendAnsi(out, color, AnsiColors::kBoldBlue);
  out.append(gutterSpaces, ' ');
  out += "| ";
  AppendAnsi(out, color, AnsiColors::kReset);
  out.append(column, ' ');

  AppendAnsi(out, color, SeverityColor(diag.severity));
  out.push_back('^');
  if (spanWidth > 1) {
    out.append(spanWidth - 1, '~');
  }
  AppendAnsi(out, color, AnsiColors::kReset);
  out.push_back('\n');
}

/// Format a single diagnostic using pre-computed LineOffsets.
std::string formatWithLineOffsets(std::string_view source, const parser::LineOffsets& lineOffsets,
                                  const ParseDiagnostic& diag,
                                  const DiagnosticRenderer::Options& options) {
  std::string out;
  const bool color = options.colorize;
  AppendSeverityHeader(out, diag, color);

  // If the range has no offset (EndOfString), we can only show the message.
  if (!diag.range.start.offset.has_value()) {
    return out;
  }

  const size_t startOffset = diag.range.start.offset.value();
  if (startOffset > source.size()) {
    return out;
  }

  const size_t line = lineOffsets.offsetToLine(startOffset);
  const size_t lineStartOffset = lineOffsets.lineOffset(line);
  const size_t column = startOffset - lineStartOffset;

  AppendAnsi(out, color, AnsiColors::kBoldBlue);
  out += "  --> ";
  AppendAnsi(out, color, AnsiColors::kReset);
  if (!options.filename.empty()) {
    out.append(options.filename);
    out.push_back(':');
  }
  out += std::to_string(line);
  out.push_back(':');
  out += std::to_string(column + 1);
  out.push_back('\n');

  const std::string_view lineContent = getLineContent(source, lineOffsets, line);
  const size_t spanWidth = ComputeSpanWidth(diag, startOffset, lineStartOffset, lineContent.size());
  AppendSourceSnippet(out, lineContent, line, column, spanWidth, diag, color);
  return out;
}

}  // namespace

std::string DiagnosticRenderer::format(std::string_view source, const ParseDiagnostic& diag,
                                       const Options& options) {
  parser::LineOffsets lineOffsets(source);
  return formatWithLineOffsets(source, lineOffsets, diag, options);
}

std::string DiagnosticRenderer::formatAll(std::string_view source, const ParseWarningSink& sink,
                                          const Options& options) {
  parser::LineOffsets lineOffsets(source);
  std::string result;
  for (const auto& diag : sink.warnings()) {
    result += formatWithLineOffsets(source, lineOffsets, diag, options);
  }
  return result;
}

}  // namespace donner
