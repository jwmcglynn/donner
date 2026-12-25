#include "tools/AssetToCpp.h"

#include <gmock/gmock.h>
#include <gtest/gtest.h>

#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <sstream>
#include <string>
#include <vector>

namespace donner::tools {
namespace {

using ::testing::Eq;
using ::testing::HasSubstr;
using ::testing::IsEmpty;
using ::testing::Optional;
using ::testing::StartsWith;

std::filesystem::path TestTempDir() {
  if (const char* testTmpDir = std::getenv("TEST_TMPDIR");
      testTmpDir != nullptr && testTmpDir[0] != '\0') {
    return std::filesystem::path(testTmpDir);
  }
  std::error_code ec;
  return std::filesystem::temp_directory_path(ec);
}

std::string ReadTextFile(const std::filesystem::path& path) {
  std::ifstream input(path, std::ios::binary);
  std::ostringstream buffer;
  buffer << input.rdbuf();
  return buffer.str();
}

void WriteBytesFile(const std::filesystem::path& path, std::span<const std::uint8_t> bytes) {
  std::ofstream output(path, std::ios::binary | std::ios::trunc);
  ASSERT_TRUE(output.is_open()) << "Failed to open " << path.string();
  output.write(reinterpret_cast<const char*>(bytes.data()),
               static_cast<std::streamsize>(bytes.size()));
  output.flush();
  ASSERT_TRUE(output.good()) << "Failed to write " << path.string();
}

TEST(AssetToCppTest, SanitizeIdentifierHandlesValidPunctuationDigitsAndEmpty) {
  EXPECT_THAT(SanitizeIdentifier("__donner_embedded_kFont"),
              Optional(Eq("__donner_embedded_kFont")));
  EXPECT_THAT(SanitizeIdentifier("dir/my-file.svg"), Optional(Eq("dir_my_file_svg")));
  EXPECT_THAT(SanitizeIdentifier("0asset.bin"), Optional(Eq("__0asset_bin")));
  EXPECT_THAT(SanitizeIdentifier("9"), Optional(Eq("__9")));
  EXPECT_THAT(SanitizeIdentifier("caf\xC3\xA9.bin"), Optional(Eq("caf___bin")));
  EXPECT_EQ(SanitizeIdentifier(""), std::nullopt);
}

TEST(AssetToCppTest, FormatAssetAsCppEmptyPayload) {
  const std::vector<std::uint8_t> empty;
  EXPECT_THAT(FormatAssetAsCpp(empty, "empty_asset"),
              Optional(Eq("unsigned char empty_asset[] = {\n"
                          "};\n"
                          "unsigned int empty_asset_len = 0;\n")));
}

TEST(AssetToCppTest, FormatAssetAsCppSingleAndPartialLine) {
  const std::vector<std::uint8_t> one = {0x0a};
  EXPECT_THAT(FormatAssetAsCpp(one, "one"), Optional(Eq("unsigned char one[] = {\n"
                                                        "  0x0a\n"
                                                        "};\n"
                                                        "unsigned int one_len = 1;\n")));

  std::vector<std::uint8_t> eleven(11);
  for (std::size_t i = 0; i < eleven.size(); ++i) {
    eleven[i] = static_cast<std::uint8_t>(i);
  }
  EXPECT_THAT(FormatAssetAsCpp(eleven, "eleven"),
              Optional(Eq("unsigned char eleven[] = {\n"
                          "  0x00, 0x01, 0x02, 0x03, 0x04, 0x05, 0x06, 0x07, 0x08, 0x09, 0x0a\n"
                          "};\n"
                          "unsigned int eleven_len = 11;\n")));
}

TEST(AssetToCppTest, FormatAssetAsCppExactMultipleOfTwelveAndMultiline) {
  std::vector<std::uint8_t> twelve(12);
  for (std::size_t i = 0; i < twelve.size(); ++i) {
    twelve[i] = static_cast<std::uint8_t>(i);
  }
  EXPECT_THAT(
      FormatAssetAsCpp(twelve, "twelve"),
      Optional(Eq("unsigned char twelve[] = {\n"
                  "  0x00, 0x01, 0x02, 0x03, 0x04, 0x05, 0x06, 0x07, 0x08, 0x09, 0x0a, 0x0b\n"
                  "};\n"
                  "unsigned int twelve_len = 12;\n")));

  std::vector<std::uint8_t> thirteen(13);
  for (std::size_t i = 0; i < thirteen.size(); ++i) {
    thirteen[i] = static_cast<std::uint8_t>(i);
  }
  EXPECT_THAT(
      FormatAssetAsCpp(thirteen, "thirteen"),
      Optional(Eq("unsigned char thirteen[] = {\n"
                  "  0x00, 0x01, 0x02, 0x03, 0x04, 0x05, 0x06, 0x07, 0x08, 0x09, 0x0a, 0x0b,\n"
                  "  0x0c\n"
                  "};\n"
                  "unsigned int thirteen_len = 13;\n")));
}

TEST(AssetToCppTest, FormatAssetAsCppAll256ByteValuesAndInvalidParams) {
  std::vector<std::uint8_t> allBytes(256);
  for (std::size_t i = 0; i < allBytes.size(); ++i) {
    allBytes[i] = static_cast<std::uint8_t>(i);
  }
  const std::optional<std::string> rendered = FormatAssetAsCpp(allBytes, "all_bytes");
  ASSERT_TRUE(rendered.has_value());
  EXPECT_THAT(*rendered, StartsWith("unsigned char all_bytes[] = {\n  0x00, 0x01, "));
  EXPECT_THAT(*rendered, HasSubstr("0xfe, 0xff\n};\nunsigned int all_bytes_len = 256;\n"));

  EXPECT_EQ(FormatAssetAsCpp(allBytes, "all_bytes", 0), std::nullopt);
  EXPECT_EQ(FormatAssetAsCpp(allBytes, ""), std::nullopt);
}

TEST(AssetToCppTest, IsSafeCliPathRejectsEmptyNulAndTraversal) {
  EXPECT_TRUE(IsSafeCliPath("third_party/public-sans/PublicSans-Medium.otf"));
  EXPECT_TRUE(IsSafeCliPath("/tmp/output.cpp"));
  EXPECT_FALSE(IsSafeCliPath(""));
  EXPECT_FALSE(IsSafeCliPath("../escape.bin"));
  EXPECT_FALSE(IsSafeCliPath("a/../b.bin"));
  EXPECT_FALSE(IsSafeCliPath(std::string_view("bad\0path", 8)));
}

TEST(AssetToCppTest, ConvertAssetFileToCppTruncatesExistingOutputAndEnforcesMaxBytes) {
  const std::filesystem::path dir = TestTempDir() / "asset_to_cpp_test";
  std::error_code ec;
  std::filesystem::create_directories(dir, ec);
  ASSERT_FALSE(ec) << ec.message();

  const std::filesystem::path inputFile = dir / "sample.bin";
  const std::filesystem::path outputFile = dir / "sample.cpp";
  const std::vector<std::uint8_t> payload = {0x01, 0x02, 0xab};
  WriteBytesFile(inputFile, payload);

  {
    std::ofstream stale(outputFile, std::ios::binary | std::ios::trunc);
    stale << "stale content much longer than the generated output file\n"
          << "second line of stale content\n";
  }

  const AssetToCppResult ok =
      ConvertAssetFileToCpp(inputFile.string(), outputFile.string(), "__donner_embedded_kSample");
  EXPECT_TRUE(ok.success) << ok.errorMessage;
  EXPECT_THAT(ReadTextFile(outputFile), Eq("unsigned char __donner_embedded_kSample[] = {\n"
                                           "  0x01, 0x02, 0xab\n"
                                           "};\n"
                                           "unsigned int __donner_embedded_kSample_len = 3;\n"));

  const AssetToCppResult tooBig = ConvertAssetFileToCpp(inputFile.string(), outputFile.string(),
                                                        "__donner_embedded_kSample", 2);
  EXPECT_FALSE(tooBig.success);
  EXPECT_THAT(tooBig.errorMessage, HasSubstr("maximum supported size"));
  // Failed bounded read must not clobber the existing output file.
  EXPECT_THAT(ReadTextFile(outputFile), HasSubstr("__donner_embedded_kSample_len = 3;"));

  const AssetToCppResult missing =
      ConvertAssetFileToCpp((dir / "missing.bin").string(), outputFile.string(), "kMissing");
  EXPECT_FALSE(missing.success);
  EXPECT_THAT(missing.errorMessage, HasSubstr("Failed to open input file"));

  const AssetToCppResult traversal =
      ConvertAssetFileToCpp("../escape.bin", outputFile.string(), "kEscape");
  EXPECT_FALSE(traversal.success);
  EXPECT_THAT(traversal.errorMessage, HasSubstr("Invalid input path"));
}

TEST(AssetToCppTest, RunAssetToCppCliValidAndErrorPaths) {
  const std::filesystem::path dir = TestTempDir() / "asset_to_cpp_cli_test";
  std::error_code ec;
  std::filesystem::create_directories(dir, ec);
  ASSERT_FALSE(ec) << ec.message();

  const std::filesystem::path inputFile = dir / "cli.bin";
  const std::filesystem::path outputFile = dir / "cli.cpp";
  const std::vector<std::uint8_t> payload = {0xde, 0xad};
  WriteBytesFile(inputFile, payload);

  const std::string inputStr = inputFile.string();
  const std::string outputStr = outputFile.string();
  {
    std::ostringstream err;
    const std::vector<std::string_view> args = {"--variable", "kCli",     "--input",
                                                inputStr,     "--output", outputStr};
    EXPECT_EQ(RunAssetToCppCli(args, err), 0);
    EXPECT_THAT(err.str(), IsEmpty());
    EXPECT_THAT(ReadTextFile(outputFile), Eq("unsigned char kCli[] = {\n"
                                             "  0xde, 0xad\n"
                                             "};\n"
                                             "unsigned int kCli_len = 2;\n"));
  }

  {
    std::ostringstream err;
    const std::vector<std::string_view> args = {"--variable", "kCli", "--input", inputStr};
    EXPECT_EQ(RunAssetToCppCli(args, err), 1);
    EXPECT_THAT(err.str(), HasSubstr("Usage:"));
  }

  {
    std::ostringstream err;
    const std::vector<std::string_view> args = {"--variable"};
    EXPECT_EQ(RunAssetToCppCli(args, err), 1);
    EXPECT_THAT(err.str(), HasSubstr("Missing value"));
  }

  {
    std::ostringstream err;
    const std::vector<std::string_view> args = {"--unknown", "value",    "--input",
                                                inputStr,    "--output", outputStr};
    EXPECT_EQ(RunAssetToCppCli(args, err), 1);
    EXPECT_THAT(err.str(), HasSubstr("Unknown flag"));
  }

  {
    std::ostringstream err;
    const std::vector<std::string_view> args = {"--variable", "",         "--input",
                                                inputStr,     "--output", outputStr};
    EXPECT_EQ(RunAssetToCppCli(args, err), 1);
    EXPECT_THAT(err.str(), HasSubstr("Invalid variable name"));
  }
}

}  // namespace
}  // namespace donner::tools
