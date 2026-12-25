#include "tools/AssetToCpp.h"

#include <array>
#include <fstream>
#include <ostream>
#include <vector>

namespace donner::tools {
namespace {

constexpr char kHexDigits[] = "0123456789abcdef";
constexpr std::size_t kReadChunkBytes = 65536;

bool IsAsciiDigit(char ch) {
  return ch >= '0' && ch <= '9';
}

bool IsAsciiAlnum(char ch) {
  return IsAsciiDigit(ch) || (ch >= 'A' && ch <= 'Z') || (ch >= 'a' && ch <= 'z');
}

void AppendHexByte(std::string& out, std::uint8_t byte) {
  out.push_back('0');
  out.push_back('x');
  out.push_back(kHexDigits[byte >> 4]);
  out.push_back(kHexDigits[byte & 0x0F]);
}

AssetToCppResult MakeError(std::string message) {
  return AssetToCppResult{false, std::move(message)};
}

struct ReadFileResult {
  bool success = false;
  std::vector<std::uint8_t> bytes;
  std::string errorMessage;
};

ReadFileResult ReadBoundedBinaryFile(std::string_view inputPath, std::size_t maxBytes) {
  std::ifstream input(std::string(inputPath), std::ios::binary);
  if (!input.is_open()) {
    return ReadFileResult{false, {}, "Failed to open input file: " + std::string(inputPath)};
  }

  std::vector<std::uint8_t> bytes;
  std::array<char, kReadChunkBytes> chunk{};
  while (input) {
    input.read(chunk.data(), static_cast<std::streamsize>(chunk.size()));
    const std::streamsize count = input.gcount();
    if (count <= 0) {
      break;
    }
    const auto chunkCount = static_cast<std::size_t>(count);
    if (chunkCount > maxBytes - bytes.size()) {
      return ReadFileResult{false, {}, "Input file exceeds maximum supported size"};
    }
    const auto* raw = reinterpret_cast<const std::uint8_t*>(chunk.data());
    bytes.insert(bytes.end(), raw, raw + chunkCount);
  }

  if (input.bad()) {
    return ReadFileResult{false, {}, "Failed while reading input file: " + std::string(inputPath)};
  }

  return ReadFileResult{true, std::move(bytes), {}};
}

struct CliOptions {
  std::string_view variableName;
  std::string_view inputPath;
  std::string_view outputPath;
  bool hasVariable = false;
  bool hasInput = false;
  bool hasOutput = false;
};

bool AssignFlag(std::string_view flag, std::string_view value, CliOptions& options,
                std::string& errorMessage) {
  if (flag == "--variable") {
    if (options.hasVariable) {
      errorMessage = "Duplicate flag: --variable";
      return false;
    }
    options.variableName = value;
    options.hasVariable = true;
    return true;
  }
  if (flag == "--input") {
    if (options.hasInput) {
      errorMessage = "Duplicate flag: --input";
      return false;
    }
    options.inputPath = value;
    options.hasInput = true;
    return true;
  }
  if (flag == "--output") {
    if (options.hasOutput) {
      errorMessage = "Duplicate flag: --output";
      return false;
    }
    options.outputPath = value;
    options.hasOutput = true;
    return true;
  }
  errorMessage = "Unknown flag: " + std::string(flag);
  return false;
}

bool ParseCliArgs(std::span<const std::string_view> args, CliOptions& options,
                  std::string& errorMessage) {
  for (std::size_t i = 0; i < args.size(); i += 2) {
    const std::string_view flag = args[i];
    if (i + 1 >= args.size()) {
      errorMessage = "Missing value for argument: " + std::string(flag);
      return false;
    }
    if (!AssignFlag(flag, args[i + 1], options, errorMessage)) {
      return false;
    }
  }
  if (!options.hasVariable || !options.hasInput || !options.hasOutput) {
    errorMessage = "Usage: asset_to_cpp --variable <name> --input <path> --output <path>";
    return false;
  }
  return true;
}

}  // namespace

std::optional<std::string> SanitizeIdentifier(std::string_view rawName) {
  if (rawName.empty()) {
    return std::nullopt;
  }

  std::string sanitized;
  const bool startsWithDigit = IsAsciiDigit(rawName.front());
  sanitized.reserve(rawName.size() + (startsWithDigit ? 2 : 0));
  if (startsWithDigit) {
    sanitized.append("__");
  }
  for (char ch : rawName) {
    sanitized.push_back(IsAsciiAlnum(ch) ? ch : '_');
  }
  return sanitized;
}

std::optional<std::string> FormatAssetAsCpp(std::span<const std::uint8_t> data,
                                            std::string_view variableName,
                                            std::size_t columnsPerLine) {
  if (columnsPerLine == 0 || data.size() > kMaxAssetBytes) {
    return std::nullopt;
  }
  const std::optional<std::string> ident = SanitizeIdentifier(variableName);
  if (!ident.has_value()) {
    return std::nullopt;
  }

  std::string output;
  // Each byte takes at most 6 characters ("0x00, ") plus header, footer, and line indentation.
  output.reserve((ident->size() * 2) + 80 + (data.size() * 6) +
                 ((data.size() / columnsPerLine) * 3));

  output.append("unsigned char ");
  output.append(*ident);
  output.append("[] = {\n");

  for (std::size_t i = 0; i < data.size(); ++i) {
    if (i == 0) {
      output.append("  ");
    } else if (i % columnsPerLine == 0) {
      output.append(",\n  ");
    } else {
      output.append(", ");
    }
    AppendHexByte(output, data[i]);
  }
  if (!data.empty()) {
    output.push_back('\n');
  }

  output.append("};\nunsigned int ");
  output.append(*ident);
  output.append("_len = ");
  output.append(std::to_string(data.size()));
  output.append(";\n");
  return output;
}

bool IsSafeCliPath(std::string_view path) {
  return !path.empty() && path.find('\0') == std::string_view::npos &&
         path.find("..") == std::string_view::npos;
}

AssetToCppResult ConvertAssetFileToCpp(std::string_view inputPath, std::string_view outputPath,
                                       std::string_view variableName, std::size_t maxBytes) {
  if (!IsSafeCliPath(inputPath)) {
    return MakeError("Invalid input path");
  }
  if (!IsSafeCliPath(outputPath)) {
    return MakeError("Invalid output path");
  }
  if (maxBytes > kMaxAssetBytes) {
    return MakeError("Configured maxBytes exceeds kMaxAssetBytes");
  }

  const ReadFileResult readResult = ReadBoundedBinaryFile(inputPath, maxBytes);
  if (!readResult.success) {
    return MakeError(readResult.errorMessage);
  }

  const std::optional<std::string> formatted = FormatAssetAsCpp(readResult.bytes, variableName);
  if (!formatted.has_value()) {
    return MakeError("Invalid variable name: " + std::string(variableName));
  }

  std::ofstream output(std::string(outputPath), std::ios::binary | std::ios::trunc);
  if (!output.is_open()) {
    return MakeError("Failed to open output file: " + std::string(outputPath));
  }
  output.write(formatted->data(), static_cast<std::streamsize>(formatted->size()));
  output.flush();
  if (!output.good()) {
    return MakeError("Failed while writing output file: " + std::string(outputPath));
  }
  return AssetToCppResult{true, {}};
}

int RunAssetToCppCli(std::span<const std::string_view> args, std::ostream& errStream) {
  CliOptions options;
  std::string parseError;
  if (!ParseCliArgs(args, options, parseError)) {
    errStream << "asset_to_cpp: " << parseError << '\n';
    return 1;
  }

  const AssetToCppResult result =
      ConvertAssetFileToCpp(options.inputPath, options.outputPath, options.variableName);
  if (!result.success) {
    errStream << "asset_to_cpp: " << result.errorMessage << '\n';
    return 1;
  }
  return 0;
}

}  // namespace donner::tools
