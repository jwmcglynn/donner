#include "donner/base/parser/DataUrlParser.h"

#include <gmock/gmock.h>
#include <gtest/gtest.h>

#include "donner/base/RcString.h"
#include "gmock/gmock.h"

namespace donner::parser {

using testing::Eq;
using testing::VariantWith;

TEST(DataUrlParser, Invalid) {
  EXPECT_THAT(DataUrlParser::Parse("data:"),
              VariantWith<DataUrlParserError>(Eq(DataUrlParserError::InvalidDataUrl)));
  EXPECT_THAT(DataUrlParser::Parse("data:image/png;base64"),
              VariantWith<DataUrlParserError>(Eq(DataUrlParserError::InvalidDataUrl)));
}

TEST(DataUrlParser, RejectsInputLargerThanLimit) {
  DataUrlParser::Options options;
  options.maximumInputSize = 3;
  EXPECT_THAT(DataUrlParser::Parse("data:,x", options),
              VariantWith<DataUrlParserError>(Eq(DataUrlParserError::InputTooLarge)));
}

TEST(DataUrlParser, RejectsExternalUrlBeforeCopyingOversizedPayload) {
  DataUrlParser::Options options;
  options.maximumExternalUrlSize = 3;
  EXPECT_THAT(DataUrlParser::Parse("asset.png", options),
              VariantWith<DataUrlParserError>(Eq(DataUrlParserError::InputTooLarge)));
  EXPECT_TRUE(std::holds_alternative<DataUrlParser::Result>(
      DataUrlParser::Parse("data:,asset.png", options)));
}

TEST(DataUrlParser, ExternalUrl) {
  auto result = DataUrlParser::Parse("http://example.com/foo.png");
  ASSERT_TRUE(std::holds_alternative<DataUrlParser::Result>(result));
  const auto& r = std::get<DataUrlParser::Result>(result);
  EXPECT_EQ(r.kind, DataUrlParser::Result::Kind::ExternalUrl);
  ASSERT_TRUE(std::holds_alternative<RcString>(r.payload));
  EXPECT_EQ(std::get<RcString>(r.payload), "http://example.com/foo.png");
}

TEST(DataUrlParser, SimpleText) {
  auto result = DataUrlParser::Parse("data:,Hello%2C%20World%21");
  ASSERT_TRUE(std::holds_alternative<DataUrlParser::Result>(result));
  const auto& r = std::get<DataUrlParser::Result>(result);
  EXPECT_EQ(r.kind, DataUrlParser::Result::Kind::Data);
  EXPECT_EQ(r.mimeType, "");

  std::string_view expectedStr = "Hello, World!";
  EXPECT_THAT(r.payload,
              testing::VariantWith<std::vector<uint8_t>>(testing::ElementsAreArray(expectedStr)));
}

TEST(DataUrlParser, SimpleBase64) {
  auto result = DataUrlParser::Parse("data:text/plain;base64,SGVsbG8sIFdvcmxkIQ==");
  ASSERT_TRUE(std::holds_alternative<DataUrlParser::Result>(result));
  const auto& r = std::get<DataUrlParser::Result>(result);
  EXPECT_EQ(r.kind, DataUrlParser::Result::Kind::Data);
  EXPECT_EQ(r.mimeType, "text/plain");

  const std::string_view expectedStr = "Hello, World!";
  EXPECT_THAT(r.payload,
              testing::VariantWith<std::vector<uint8_t>>(testing::ElementsAreArray(expectedStr)));
}

TEST(DataUrlParser, MimeTypeWithParameters) {
  auto result =
      DataUrlParser::Parse("data:text/html;charset=utf-8,%3Ch1%3EHello%2C%20World%21%3C%2Fh1%3E");
  ASSERT_TRUE(std::holds_alternative<DataUrlParser::Result>(result));
  const auto& r = std::get<DataUrlParser::Result>(result);
  EXPECT_EQ(r.kind, DataUrlParser::Result::Kind::Data);
  EXPECT_EQ(r.mimeType, "text/html");

  const std::string_view expectedStr = "<h1>Hello, World!</h1>";
  EXPECT_THAT(r.payload,
              testing::VariantWith<std::vector<uint8_t>>(testing::ElementsAreArray(expectedStr)));
}

TEST(DataUrlParser, MimeTypeWithParametersAndBase64) {
  auto result =
      DataUrlParser::Parse("data:text/html;charset=utf-8;base64,PGgxPkhlbGxvLCBXb3JsZCE8L2gxPg==");
  ASSERT_TRUE(std::holds_alternative<DataUrlParser::Result>(result));
  const auto& r = std::get<DataUrlParser::Result>(result);
  EXPECT_EQ(r.kind, DataUrlParser::Result::Kind::Data);
  EXPECT_EQ(r.mimeType, "text/html");

  const std::string_view expectedStr = "<h1>Hello, World!</h1>";
  EXPECT_THAT(r.payload,
              testing::VariantWith<std::vector<uint8_t>>(testing::ElementsAreArray(expectedStr)));
}

TEST(DataUrlParser, FontWoff) {
  auto result = DataUrlParser::Parse("data:application/x-font-woff;charset=utf-8;base64,d09GRg==");
  ASSERT_TRUE(std::holds_alternative<DataUrlParser::Result>(result));
  const auto& r = std::get<DataUrlParser::Result>(result);
  EXPECT_EQ(r.kind, DataUrlParser::Result::Kind::Data);
  EXPECT_EQ(r.mimeType, "application/x-font-woff");

  EXPECT_THAT(r.payload,
              testing::VariantWith<std::vector<uint8_t>>(testing::ElementsAre('w', 'O', 'F', 'F')));
}

/// @test that a valid URL-encoded data URL with an explicit MIME type is decoded.
TEST(DataUrlParser, UrlEncodedWithMime) {
  // Here, the comma separates the MIME type from the data.
  // "hello%20world" should URL-decode to "hello world".
  auto result = DataUrlParser::Parse("data:text/plain,hello%20world");
  ASSERT_TRUE(std::holds_alternative<DataUrlParser::Result>(result));
  const auto& r = std::get<DataUrlParser::Result>(result);
  EXPECT_EQ(r.kind, DataUrlParser::Result::Kind::Data);
  EXPECT_EQ(r.mimeType, "text/plain");

  const std::string_view expectedStr = "hello world";
  EXPECT_THAT(r.payload,
              testing::VariantWith<std::vector<uint8_t>>(testing::ElementsAreArray(expectedStr)));
}

/// @test that a valid URL-encoded data URL without an explicit MIME type is decoded.
TEST(DataUrlParser, UrlEncodedNoMime) {
  // With no explicit MIME type, defaults to text/plain.
  auto result = DataUrlParser::Parse("data:,hello%20world");
  ASSERT_TRUE(std::holds_alternative<DataUrlParser::Result>(result));
  const auto& r = std::get<DataUrlParser::Result>(result);
  EXPECT_EQ(r.kind, DataUrlParser::Result::Kind::Data);
  EXPECT_EQ(r.mimeType, "");

  const std::string_view expectedStr = "hello world";
  EXPECT_THAT(r.payload,
              testing::VariantWith<std::vector<uint8_t>>(testing::ElementsAreArray(expectedStr)));
}

/// @test that the first '#' ends the data, and that nothing after it is read as data.
TEST(DataUrlParser, FragmentIsNotData) {
  const auto dataIs = [](std::string_view expected) {
    return VariantWith<DataUrlParser::Result>(
        testing::Field("payload", &DataUrlParser::Result::payload,
                       VariantWith<std::vector<uint8_t>>(testing::ElementsAreArray(expected))));
  };
  EXPECT_THAT(DataUrlParser::Parse("data:text/plain,a#b"), dataIs("a"));
  EXPECT_THAT(DataUrlParser::Parse("data:text/plain,a%23b#c"), dataIs("a#b"));
  EXPECT_THAT(DataUrlParser::Parse("data:text/plain,a?b,c#d,e#f"), dataIs("a?b,c"));
  EXPECT_THAT(DataUrlParser::Parse("data:text/plain,a #b"), dataIs("a "));
  EXPECT_THAT(DataUrlParser::Parse("data:text/plain,#a"), dataIs(""));
  EXPECT_THAT(DataUrlParser::Parse("data:text/plain;base64,dGVzdA==#view"), dataIs("test"));
  EXPECT_THAT(DataUrlParser::Parse("data:text/plain;base64,dGVz#dA=="), dataIs("tes"));
  EXPECT_THAT(DataUrlParser::Parse("data:text/plain;base64,dGVzdA==#!!"), dataIs("test"));
}

/// @test that a comma after the '#' does not start the data.
TEST(DataUrlParser, FragmentBeforeTheComma) {
  for (const std::string_view uri :
       {"data:#", "data:#,a", "data:text/plain#,a", "data:text/plain;base64#,dGVzdA=="}) {
    SCOPED_TRACE(uri);
    EXPECT_THAT(DataUrlParser::Parse(uri),
                VariantWith<DataUrlParserError>(Eq(DataUrlParserError::InvalidDataUrl)));
  }
}

/// @test that an external URL keeps its fragment.
TEST(DataUrlParser, ExternalUrlKeepsItsFragment) {
  EXPECT_THAT(DataUrlParser::Parse("a.svg#b,c"),
              VariantWith<DataUrlParser::Result>(
                  testing::Field("payload", &DataUrlParser::Result::payload,
                                 VariantWith<RcString>(Eq(RcString("a.svg#b,c"))))));
}

/// @test that an invalid base64 data URL is handled appropriately.
TEST(DataUrlParser, InvalidBase64) {
  // "!!!!" is not valid base64 and should result in an error.
  auto result = DataUrlParser::Parse("data:image/png;base64,!!!!");
  EXPECT_THAT(result, VariantWith<DataUrlParserError>(Eq(DataUrlParserError::InvalidDataUrl)));
}

}  // namespace donner::parser
