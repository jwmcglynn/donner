#pragma once
/// @file
/// Converts binary asset files into C++ byte-array definitions for static embedding.

#include <cstddef>
#include <cstdint>
#include <iosfwd>
#include <optional>
#include <span>
#include <string>
#include <string_view>

namespace donner::tools {

/// Maximum supported input asset size in bytes (64 MiB).
inline constexpr std::size_t kMaxAssetBytes = 64 * 1024 * 1024;

/// Default number of byte literals emitted per line in the generated C++ array.
inline constexpr std::size_t kDefaultColumnsPerLine = 12;

/// Outcome of converting an asset file into a generated C++ source file.
struct AssetToCppResult {
  bool success = false;      //!< True if the output file was written successfully.
  std::string errorMessage;  //!< Human-readable error message when `success` is false.
};

/**
 * Sanitize a raw symbol name into a valid ASCII C++ identifier.
 *
 * Non-alphanumeric characters are replaced with `_`. If the name starts with an ASCII digit,
 * `__` is prepended.
 *
 * @param rawName Input symbol name to sanitize.
 * @return Sanitized identifier, or `std::nullopt` if `rawName` is empty.
 */
std::optional<std::string> SanitizeIdentifier(std::string_view rawName);

/**
 * Format raw asset bytes as a C++ `unsigned char` array and `unsigned int` length definition.
 *
 * @param data Asset bytes to embed.
 * @param variableName Raw variable name to sanitize and define.
 * @param columnsPerLine Number of hex byte literals emitted per line (must be >= 1).
 * @return Generated C++ source text, or `std::nullopt` on invalid parameters or oversized input.
 */
std::optional<std::string> FormatAssetAsCpp(std::span<const std::uint8_t> data,
                                            std::string_view variableName,
                                            std::size_t columnsPerLine = kDefaultColumnsPerLine);

/**
 * Check that a CLI file path is non-empty, contains no embedded NUL bytes, and has no parent
 * directory traversal (`..`).
 *
 * @param path File path to validate.
 * @return True if the path is safe to open.
 */
bool IsSafeCliPath(std::string_view path);

/**
 * Read a binary asset file and write its C++ byte-array definition to `outputPath`.
 *
 * Reads at most `maxBytes` before opening or truncating `outputPath`, failing closed if the input
 * is missing, unreadable, or exceeds `maxBytes`.
 *
 * @param inputPath Source binary asset path.
 * @param outputPath Destination C++ source file path (created or truncated).
 * @param variableName Variable name to define in the output file.
 * @param maxBytes Maximum allowed input size in bytes.
 * @return Result indicating success or describing the failure.
 */
AssetToCppResult ConvertAssetFileToCpp(std::string_view inputPath, std::string_view outputPath,
                                       std::string_view variableName,
                                       std::size_t maxBytes = kMaxAssetBytes);

/**
 * Execute the `asset_to_cpp` CLI entrypoint with parsed argument views.
 *
 * Expects `--variable <name> --input <path> --output <path>`.
 *
 * @param args Command-line arguments excluding `argv[0]`.
 * @param errStream Stream for error diagnostics.
 * @return Process exit code (`0` on success, `1` on error).
 */
int RunAssetToCppCli(std::span<const std::string_view> args, std::ostream& errStream);

}  // namespace donner::tools
