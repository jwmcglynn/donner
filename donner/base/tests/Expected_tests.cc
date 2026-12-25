#include "donner/base/Expected.h"

#include <gmock/gmock.h>
#include <gtest/gtest.h>

#include <memory>
#include <optional>
#include <ostream>
#include <string>
#include <type_traits>
#include <utility>
#include <vector>

using testing::ElementsAre;
using testing::Eq;
using testing::IsNull;
using testing::Ne;
using testing::Not;
using testing::Optional;
using testing::Pointee;

namespace donner {
namespace {

/// Whether `if (result)` compiles.
template <typename T>
concept TestableAsBool = requires(const T& result) { static_cast<bool>(result); };

static_assert(TestableAsBool<Expected<int, std::string>>);
static_assert(TestableAsBool<Expected<void, std::string>>);
static_assert(!TestableAsBool<Expected<bool, std::string>>);
static_assert(!TestableAsBool<Expected<std::optional<int>, std::string>>);
static_assert(!TestableAsBool<Expected<std::optional<bool>, std::string>>);
// Only the value type matters, and only `std::optional` itself.
static_assert(TestableAsBool<Expected<int, std::optional<int>>>);
static_assert(TestableAsBool<Expected<void, std::optional<int>>>);
static_assert(TestableAsBool<Expected<std::unique_ptr<int>, std::string>>);
static_assert(TestableAsBool<Expected<std::vector<std::optional<int>>, std::string>>);

/// A type whose `std::optional` has an output operator, like the types in `donner::svg`.
struct PrintableInOptional {
  friend std::ostream& operator<<(std::ostream& os, const std::optional<PrintableInOptional>&) {
    return os;
  }
};

/// Whether `os << result` compiles.
template <typename T>
concept Printable = requires(std::ostream& os, const T& result) { os << result; };

static_assert(Printable<Expected<int, std::string>>);
static_assert(Printable<Expected<void, std::string>>);
static_assert(Printable<std::optional<PrintableInOptional>>);
static_assert(!Printable<Expected<std::optional<PrintableInOptional>, std::string>>);

// Only an explicit test is allowed, so that a result cannot be stored as a `bool` by mistake.
static_assert(!std::is_convertible_v<Expected<int, std::string>, bool>);
static_assert(!std::is_convertible_v<Expected<void, std::string>, bool>);
static_assert(!std::is_constructible_v<bool, Expected<bool, std::string>>);

static_assert(std::is_copy_constructible_v<Expected<int, std::string>>);
static_assert(!std::is_copy_constructible_v<Expected<std::unique_ptr<int>, std::string>>);
static_assert(!std::is_copy_constructible_v<Expected<int, std::unique_ptr<int>>>);

static_assert(!std::is_default_constructible_v<Expected<int, std::string>>);
static_assert(std::is_same_v<Expected<int, std::string>::value_type, int>);
static_assert(std::is_same_v<Expected<int, std::string>::error_type, std::string>);
static_assert(std::is_same_v<Expected<void, std::string>::value_type, void>);

/// A string that is too long for the inline storage, so that leaks and double frees are visible.
std::string LongString(char c) {
  return std::string(100, c);
}

using StringOrInt = Expected<std::string, int>;
using VectorOrString = Expected<std::vector<int>, std::string>;

}  // namespace

TEST(Expected, HoldsAValue) {
  const VectorOrString result = std::vector<int>{1, 2};

  ASSERT_THAT(result.has_value(), Eq(true));
  EXPECT_THAT(static_cast<bool>(result), Eq(true));
  EXPECT_THAT(result.value(), ElementsAre(1, 2));
  EXPECT_THAT(*result, ElementsAre(1, 2));
  EXPECT_THAT(result->size(), Eq(2u));
  EXPECT_THAT(result, Optional(ElementsAre(1, 2)));
}

TEST(Expected, HoldsAnError) {
  const VectorOrString result = Unexpected(LongString('e'));

  ASSERT_THAT(result.has_value(), Eq(false));
  EXPECT_THAT(static_cast<bool>(result), Eq(false));
  EXPECT_THAT(result.error(), Eq(LongString('e')));
  EXPECT_THAT(result, Not(Optional(testing::_)));
}

TEST(Expected, SameTypeForValueAndError) {
  const Expected<int, int> value = 1;
  const Expected<int, int> error = Unexpected(1);

  EXPECT_THAT(value.has_value(), Eq(true));
  EXPECT_THAT(error.has_value(), Eq(false));
  EXPECT_THAT(value, Ne(error));
}

TEST(Expected, ValueCanBeChanged) {
  VectorOrString result = std::vector<int>{1};
  result->push_back(2);
  (*result).push_back(3);
  result.value().push_back(4);

  EXPECT_THAT(*result, ElementsAre(1, 2, 3, 4));
}

TEST(Expected, ValueOr) {
  const VectorOrString value = std::vector<int>{1};
  const VectorOrString error = Unexpected(std::string("e"));

  EXPECT_THAT(value.value_or(std::vector<int>{9}), ElementsAre(1));
  EXPECT_THAT(error.value_or(std::vector<int>{9}), ElementsAre(9));
  EXPECT_THAT(VectorOrString(value).value_or(std::vector<int>{9}), ElementsAre(1));
  EXPECT_THAT(VectorOrString(error).value_or(std::vector<int>{9}), ElementsAre(9));
}

TEST(Expected, MoveOnlyValueAndError) {
  Expected<std::unique_ptr<int>, std::unique_ptr<std::string>> value = std::make_unique<int>(7);
  EXPECT_THAT(std::move(value).value(), Pointee(7));
  Expected<std::unique_ptr<int>, std::unique_ptr<std::string>> moved = std::move(value);
  EXPECT_THAT(*moved, Pointee(7));
  const std::unique_ptr<int> taken = *std::move(moved);
  EXPECT_THAT(taken, Pointee(7));
  EXPECT_THAT(moved.value(), IsNull());

  Expected<std::unique_ptr<int>, std::unique_ptr<std::string>> error =
      Unexpected(std::make_unique<std::string>("e"));
  const std::unique_ptr<std::string> takenError = std::move(error).error();
  EXPECT_THAT(takenError, Pointee(Eq("e")));
}

TEST(Expected, CopyIsIndependent) {
  VectorOrString original = std::vector<int>{1};
  VectorOrString copy = original;
  copy->push_back(2);

  EXPECT_THAT(*original, ElementsAre(1));
  EXPECT_THAT(*copy, ElementsAre(1, 2));
}

TEST(Expected, AssignmentBetweenAllStates) {
  const StringOrInt valueA = LongString('a');
  const StringOrInt valueB = LongString('b');
  const StringOrInt error = Unexpected(1);
  for (const StringOrInt& from : {valueA, valueB, error}) {
    for (const StringOrInt& to : {valueA, valueB, error}) {
      StringOrInt copied = to;
      copied = from;
      EXPECT_THAT(copied, Eq(from));

      StringOrInt source = from;
      StringOrInt moved = to;
      moved = std::move(source);
      EXPECT_THAT(moved, Eq(from));
    }
  }
}

TEST(Expected, SelfAssignmentKeepsTheValue) {
  StringOrInt result = LongString('a');
  const StringOrInt& alias = result;
  result = alias;

  EXPECT_THAT(*result, Eq(LongString('a')));
}

TEST(Expected, Equality) {
  const VectorOrString value = std::vector<int>{1};
  const VectorOrString error = Unexpected(std::string("e"));

  EXPECT_THAT(value, Eq(std::vector<int>{1}));
  EXPECT_THAT(value, Ne(std::vector<int>{2}));
  EXPECT_THAT(error, Ne(std::vector<int>{1}));
  EXPECT_THAT(error, Eq(VectorOrString(Unexpected(std::string("e")))));
  EXPECT_THAT(error, Ne(VectorOrString(Unexpected(std::string("f")))));
}

TEST(Expected, EmptyOptionalIsAValue) {
  const Expected<std::optional<int>, std::string> result = std::optional<int>();

  ASSERT_THAT(result.has_value(), Eq(true));
  EXPECT_THAT(*result, Eq(std::nullopt));
}

TEST(Expected, VoidHoldsSuccessOrAnError) {
  const Expected<void, std::string> success;
  const Expected<void, std::string> error = Unexpected(std::string("e"));

  EXPECT_THAT(success.has_value(), Eq(true));
  EXPECT_THAT(static_cast<bool>(success), Eq(true));
  success.value();
  EXPECT_THAT(error.has_value(), Eq(false));
  EXPECT_THAT(static_cast<bool>(error), Eq(false));
  EXPECT_THAT(error.error(), Eq("e"));
  const Expected<void, std::string> copy = error;
  EXPECT_THAT(copy, Eq(error));
  EXPECT_THAT(success, Ne(error));
}

TEST(Expected, Output) {
  const Expected<int, std::string> value = 7;
  const Expected<int, std::string> error = Unexpected(std::string("e"));
  const Expected<void, std::string> success;
  const Expected<void, std::string> voidError = Unexpected(std::string("e"));

  EXPECT_THAT(testing::PrintToString(value), Eq("7"));
  EXPECT_THAT(testing::PrintToString(error), Eq("error: e"));
  EXPECT_THAT(testing::PrintToString(success), Eq("success"));
  EXPECT_THAT(testing::PrintToString(voidError), Eq("error: e"));
}

TEST(ExpectedDeathTest, ReadingTheWrongStateStops) {
  const VectorOrString value = std::vector<int>{1};
  const VectorOrString error = Unexpected(std::string("e"));
  const Expected<void, std::string> success;
  const Expected<void, std::string> voidError = Unexpected(std::string("e"));

  EXPECT_DEATH((void)error.value(), "");
  EXPECT_DEATH((void)*error, "");
  EXPECT_DEATH((void)error->size(), "");
  EXPECT_DEATH((void)value.error(), "");
  EXPECT_DEATH((void)success.error(), "");
  EXPECT_DEATH(voidError.value(), "");
}

}  // namespace donner
