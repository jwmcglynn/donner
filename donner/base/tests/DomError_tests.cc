#include "donner/base/DomError.h"

#include <gmock/gmock.h>
#include <gtest/gtest.h>

#include "donner/base/tests/DomErrorTestUtils.h"

using testing::Eq;
using testing::Ne;
using testing::Not;

namespace donner {

TEST(DomError, NamesAreTheOnesScriptsSee) {
  EXPECT_THAT(DomErrorName(DomErrorType::IndexSizeError), Eq("IndexSizeError"));
  EXPECT_THAT(DomErrorName(DomErrorType::HierarchyRequestError), Eq("HierarchyRequestError"));
  EXPECT_THAT(DomErrorName(DomErrorType::WrongDocumentError), Eq("WrongDocumentError"));
  EXPECT_THAT(DomErrorName(DomErrorType::InvalidCharacterError), Eq("InvalidCharacterError"));
  EXPECT_THAT(DomErrorName(DomErrorType::NotFoundError), Eq("NotFoundError"));
  EXPECT_THAT(DomErrorName(DomErrorType::NotSupportedError), Eq("NotSupportedError"));
  EXPECT_THAT(DomErrorName(DomErrorType::InvalidStateError), Eq("InvalidStateError"));
  EXPECT_THAT(DomErrorName(DomErrorType::SyntaxError), Eq("SyntaxError"));
  EXPECT_THAT(DomErrorName(DomErrorType::NamespaceError), Eq("NamespaceError"));
  EXPECT_THAT(DomErrorName(DomErrorType::OperationError), Eq("OperationError"));
  EXPECT_THAT(DomErrorName(DomErrorType::TypeError), Eq("TypeError"));
}

TEST(DomError, OnlyTypeErrorIsNotADomException) {
  EXPECT_THAT(IsDomException(DomErrorType::TypeError), Eq(false));
  EXPECT_THAT(IsDomException(DomErrorType::IndexSizeError), Eq(true));
  EXPECT_THAT(IsDomException(DomErrorType::OperationError), Eq(true));
}

TEST(DomError, EqualityAndOutput) {
  const DomError error{DomErrorType::NotFoundError, "No such child"};

  EXPECT_THAT(error, Eq(DomError{DomErrorType::NotFoundError, "No such child"}));
  EXPECT_THAT(error, Ne(DomError{DomErrorType::NotFoundError, "Other"}));
  EXPECT_THAT(error, Ne(DomError{DomErrorType::SyntaxError, "No such child"}));
  EXPECT_THAT(testing::PrintToString(error), Eq("NotFoundError: No such child"));
}

TEST(DomErrorTestUtils, MatchersTellValuesFromErrors) {
  const Expected<bool, DomError> no = false;
  const Expected<bool, DomError> syntaxError =
      Unexpected(DomError{DomErrorType::SyntaxError, "Bad"});
  const Expected<void, DomError> success;

  EXPECT_THAT(no, HoldsValue(false));
  EXPECT_THAT(no, Not(HoldsValue(true)));
  EXPECT_THAT(no, Not(IsDomError(DomErrorType::SyntaxError)));
  EXPECT_THAT(syntaxError, IsDomError(DomErrorType::SyntaxError));
  EXPECT_THAT(syntaxError, Not(IsDomError(DomErrorType::TypeError)));
  EXPECT_THAT(syntaxError, Not(HoldsValue(false)));
  EXPECT_THAT(success, Succeeds());
  EXPECT_THAT(syntaxError, Not(Succeeds()));
}

}  // namespace donner
