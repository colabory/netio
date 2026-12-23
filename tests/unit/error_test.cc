#include <gtest/gtest.h>

#include <set>
#include <string>

#include "netio/base/error.h"

namespace netio {
namespace {

// ---- ToString / CategoryOf ----

TEST(ErrorTest, ToStringIsNonEmptyForKnownCodes) {
  const ErrorCode codes[] = {
      ErrorCode::kOk,
      ErrorCode::kSystemError,
      ErrorCode::kInvalidArgument,
      ErrorCode::kResourceExhausted,
      ErrorCode::kNotRunning,
      ErrorCode::kConnectionClosed,
      ErrorCode::kShutdownInProgress,
      ErrorCode::kInvalidState,
      ErrorCode::kQueueFull,
      ErrorCode::kWouldBlock,
      ErrorCode::kTimeout,
      ErrorCode::kDecodeError,
      ErrorCode::kEncodeError,
      ErrorCode::kFrameTooLarge,
      ErrorCode::kProtocolError,
      ErrorCode::kUnsupported,
      ErrorCode::kPluginError,
      ErrorCode::kAbiMismatch,
  };
  std::set<std::string> names;
  for (ErrorCode code : codes) {
    const std::string_view name = ToString(code);
    EXPECT_FALSE(name.empty());
    names.emplace(name);
  }
  EXPECT_EQ(names.size(), sizeof(codes) / sizeof(codes[0]));
}

TEST(ErrorTest, ToStringUnknownValueFallsBack) {
  EXPECT_EQ(ToString(static_cast<ErrorCode>(9999)), "unknown");
}

TEST(ErrorTest, IsOkOnlyForOk) {
  EXPECT_TRUE(IsOk(ErrorCode::kOk));
  EXPECT_FALSE(IsOk(ErrorCode::kTimeout));
}

TEST(ErrorTest, CategoryOfGroups) {
  EXPECT_EQ(CategoryOf(ErrorCode::kOk), ErrorCategory::kNone);
  EXPECT_EQ(CategoryOf(ErrorCode::kSystemError), ErrorCategory::kSystem);
  EXPECT_EQ(CategoryOf(ErrorCode::kResourceExhausted), ErrorCategory::kSystem);
  EXPECT_EQ(CategoryOf(ErrorCode::kInvalidArgument), ErrorCategory::kArgument);
  EXPECT_EQ(CategoryOf(ErrorCode::kConnectionClosed), ErrorCategory::kState);
  EXPECT_EQ(CategoryOf(ErrorCode::kShutdownInProgress), ErrorCategory::kState);
  EXPECT_EQ(CategoryOf(ErrorCode::kQueueFull), ErrorCategory::kFlowControl);
  EXPECT_EQ(CategoryOf(ErrorCode::kTimeout), ErrorCategory::kTimeout);
  EXPECT_EQ(CategoryOf(ErrorCode::kDecodeError), ErrorCategory::kProtocol);
  EXPECT_EQ(CategoryOf(ErrorCode::kFrameTooLarge), ErrorCategory::kProtocol);
  EXPECT_EQ(CategoryOf(ErrorCode::kPluginError), ErrorCategory::kExtension);
  EXPECT_EQ(CategoryOf(ErrorCode::kAbiMismatch), ErrorCategory::kExtension);
}

// ---- Error ----

TEST(ErrorTest, DefaultErrorIsOk) {
  const Error err;
  EXPECT_TRUE(err.ok());
  EXPECT_TRUE(static_cast<bool>(err));
}

TEST(ErrorTest, MakeSystemErrorCarriesErrno) {
  const Error err = MakeSystemError(11, "eagain");
  EXPECT_FALSE(err.ok());
  EXPECT_EQ(err.code, ErrorCode::kSystemError);
  EXPECT_EQ(err.sys_errno, 11);
  ASSERT_NE(err.detail, nullptr);
  EXPECT_STREQ(err.detail, "eagain");
}

// ---- Result<T> ----

TEST(ResultTest, OkState) {
  const Result<int> r(42);
  EXPECT_TRUE(r.ok());
  EXPECT_TRUE(static_cast<bool>(r));
  EXPECT_EQ(r.value(), 42);
  EXPECT_TRUE(r.error().ok());
}

TEST(ResultTest, ErrorState) {
  const Result<int> r(Error{ErrorCode::kTimeout, 0, nullptr});
  EXPECT_FALSE(r.ok());
  EXPECT_FALSE(static_cast<bool>(r));
  EXPECT_EQ(r.error().code, ErrorCode::kTimeout);
}

TEST(ResultTest, MoveOnlyValue) {
  Result<int> src(7);
  Result<int> dst(std::move(src));
  EXPECT_TRUE(dst.ok());
  EXPECT_EQ(dst.value(), 7);
}

// ---- Result<void> ----

TEST(ResultTest, VoidOkAndError) {
  const Result<void> ok_result;
  EXPECT_TRUE(ok_result.ok());
  EXPECT_TRUE(static_cast<bool>(ok_result));

  const Result<void> err_result(Error{ErrorCode::kInvalidState, 0, nullptr});
  EXPECT_FALSE(err_result.ok());
  EXPECT_EQ(err_result.error().code, ErrorCode::kInvalidState);
}

// ---- NETIO_TRY ----

Result<int> Double(int x) {
  return Result<int>(x * 2);
}

Result<int> DoubleAndPropagate(const Result<int>& in) {
  NETIO_TRY(in);
  return Double(in.value());
}

TEST(ResultTest, NetioTryPropagatesSuccess) {
  Result<int> r = DoubleAndPropagate(Result<int>(5));
  ASSERT_TRUE(r.ok());
  EXPECT_EQ(r.value(), 10);
}

TEST(ResultTest, NetioTryPropagatesErrorCode) {
  Result<int> r = DoubleAndPropagate(Result<int>(Error{ErrorCode::kProtocolError, 0, nullptr}));
  ASSERT_FALSE(r.ok());
  EXPECT_EQ(r.error().code, ErrorCode::kProtocolError);
}

}  // namespace
}  // namespace netio
