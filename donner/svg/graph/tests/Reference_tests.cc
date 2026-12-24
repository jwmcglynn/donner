#include "donner/svg/graph/Reference.h"

#include <gtest/gtest.h>

#include <string>
#include <string_view>

namespace donner::svg {
namespace {

TEST(ReferenceTest, SameDocumentFragment) {
  Reference ref("#myId");
  EXPECT_FALSE(ref.isExternal());
  EXPECT_EQ(ref.documentUrl(), "");
  EXPECT_EQ(ref.fragment(), "myId");
}

TEST(ReferenceTest, ExternalWithFragment) {
  Reference ref("file.svg#elementId");
  EXPECT_TRUE(ref.isExternal());
  EXPECT_EQ(ref.documentUrl(), "file.svg");
  EXPECT_EQ(ref.fragment(), "elementId");
}

TEST(ReferenceTest, ExternalWithoutFragment) {
  Reference ref("file.svg");
  EXPECT_TRUE(ref.isExternal());
  EXPECT_EQ(ref.documentUrl(), "file.svg");
  EXPECT_EQ(ref.fragment(), "");
}

TEST(ReferenceTest, ExternalWithPath) {
  Reference ref("path/to/file.svg#rect1");
  EXPECT_TRUE(ref.isExternal());
  EXPECT_EQ(ref.documentUrl(), "path/to/file.svg");
  EXPECT_EQ(ref.fragment(), "rect1");
}

TEST(ReferenceTest, EmptyHref) {
  Reference ref("");
  EXPECT_FALSE(ref.isExternal());
  EXPECT_EQ(ref.documentUrl(), "");
  EXPECT_EQ(ref.fragment(), "");
}

TEST(ReferenceTest, FragmentOnly) {
  Reference ref("#");
  EXPECT_FALSE(ref.isExternal());
  EXPECT_EQ(ref.documentUrl(), "");
  EXPECT_EQ(ref.fragment(), "");
}

TEST(ReferenceTest, DataUrlNotExternal) {
  Reference ref("data:image/svg+xml;base64,PHN2Zz4=");
  EXPECT_FALSE(ref.isExternal());
  EXPECT_EQ(ref.documentUrl(), "");
  EXPECT_EQ(ref.fragment(), "");
}

TEST(ReferenceTest, ExternalWithTrailingHash) {
  Reference ref("file.svg#");
  EXPECT_TRUE(ref.isExternal());
  EXPECT_EQ(ref.documentUrl(), "file.svg");
  EXPECT_EQ(ref.fragment(), "");
}

TEST(ReferenceTest, AccessorsIgnoreSurroundingWhiteSpace) {
  const Reference local(" \t#my id\n");
  EXPECT_FALSE(local.isExternal());
  EXPECT_EQ(local.url(), "#my id");
  EXPECT_EQ(local.documentUrl(), "");
  EXPECT_EQ(local.fragment(), "my id");
  EXPECT_EQ(local.href, " \t#my id\n");

  const Reference external("\r\n fi\nle.svg#a ");
  EXPECT_TRUE(external.isExternal());
  EXPECT_EQ(external.documentUrl(), "file.svg");
  EXPECT_EQ(external.fragment(), "a");

  const Reference data(" data:image/svg+xml,#a ");
  EXPECT_FALSE(data.isExternal());
  EXPECT_EQ(data.documentUrl(), "");
  EXPECT_EQ(data.fragment(), "");

  EXPECT_FALSE(Reference(" \t ").isExternal());
  EXPECT_EQ(Reference("# red").fragment(), " red");
}

TEST(ReferenceTest, FragmentIsDecodedOnce) {
  EXPECT_EQ(Reference(" #a%20b ").decodedFragment(), "a b");
  EXPECT_EQ(Reference("#a%2520b").decodedFragment(), "a%20b");
  EXPECT_EQ(Reference("#%zz%20%4").decodedFragment(), "%zz %4");
  EXPECT_EQ(Reference("#a").decodedFragment(), "a");
  EXPECT_EQ(Reference("#%ED%A0%80").decodedFragment(), "");
}

TEST(ReferenceTest, SameDocumentId) {
  EXPECT_EQ(Reference("#a%20b").sameDocumentId(), "a b");
  EXPECT_EQ(Reference(" #a b ").sameDocumentId(), "a b");
  EXPECT_EQ(Reference("#%41").sameDocumentId(), "A");
  EXPECT_EQ(Reference("#%2541").sameDocumentId(), "%41");
  EXPECT_EQ(Reference("file.svg#a").sameDocumentId(), "");
  EXPECT_EQ(Reference("#%00").sameDocumentId(), "");
  EXPECT_EQ(Reference("").sameDocumentId(), "");
}

TEST(ReferenceTest, UrlForIdNamesTheId) {
  EXPECT_EQ(Reference::UrlForId("a"), "#a");
  EXPECT_EQ(Reference::UrlForId("a%20b"), "#a%2520b");
  for (const std::string_view id :
       {"a", " a ", "a%20b", "a%2520b", "%%41", "%4%41", "50%", "a\tb\n", "\xC3\xA9", "a#b"}) {
    EXPECT_EQ(Reference(Reference::UrlForId(id)).decodedFragment(), id);
  }
}

TEST(ReferenceTest, RejectsOversizedNullAndInvalidUtf8RepresentationsBeforeLookup) {
  EXPECT_FALSE(Reference(RcString(std::string(Reference::kMaximumHrefBytes + 1, 'a')))
                   .hasSafeRepresentation());
  EXPECT_FALSE(Reference(RcString(std::string_view("#a\0b", 4))).hasSafeRepresentation());
  constexpr char kInvalidUtf8[] = "#\xED\xA0\x80";
  EXPECT_FALSE(Reference(RcString(std::string_view(kInvalidUtf8, sizeof(kInvalidUtf8) - 1)))
                   .hasSafeRepresentation());
}

/// The decoded fragment is an element ID, and one that cannot be an ID is empty.
TEST(ReferenceTest, DecodedFragment) {
  EXPECT_EQ(Reference("file.svg#left").decodedFragment(), "left");
  EXPECT_EQ(Reference("#a%20b").decodedFragment(), "a b");
  EXPECT_EQ(Reference("file.svg#%C3%A9").decodedFragment(), "\xC3\xA9");
  EXPECT_EQ(Reference("file.svg#50%").decodedFragment(), "50%");
  EXPECT_EQ(Reference("file.svg").decodedFragment(), "");
  EXPECT_EQ(Reference("file.svg#a%00b").decodedFragment(), "");
  EXPECT_EQ(Reference("file.svg#%FF").decodedFragment(), "");
}

}  // namespace
}  // namespace donner::svg
