#pragma once
#include <string>
#include <cstdint>
#include <optional>
#include <cassert>

namespace jet4 {

enum class ErrorCode {
    Ok = 0,
    IoError,
    NotFound,
    AlreadyExists,
    InvalidArgument,
    CorruptFile,
    NotAJetDatabase,
    UnknownPageType,
    CorruptUsageMap,
    BadUsageMapType,
    DoubleOwnedPage,
    LeakedPage,
    UsedPageMarkedFree,
    ForeignDataPage,
    UnsupportedVersion,
    UnsupportedCodePage,
    TruncatedPage,
    PasswordProtected,
    UnsupportedComplexType,
    LongValueTooLarge,
    TruncatedLongValue,
    LongValueCycle,
    LongValueTooLong,
    LongValueLengthMismatch,
    TdefCycle,
    TdefLengthMismatch,
    OverflowCycle,
    OverflowTooLong,
    UnsupportedFormat,
    UnsupportedSortOrder,
    EncryptedDatabase,
    DatabaseBusy,
    DatabaseFull,
    FileInUse,
    RowTooLarge,
    TextNotRepresentable,
    DuplicateKey,
    ValidationFailed,
    TransactionAlreadyActive,
    TransactionAlreadyCommitted,
    NoActiveTransaction,
    ReadOnly,
    PermissionDenied,
    NotImplemented,
    InternalError,
};

struct ErrorContext {
    std::string table;
    std::string column;
    std::uint32_t page = 0;
    std::uint16_t row = 0;
    std::string detail;
};

class Status {
public:
    Status() = default;
    Status(ErrorCode code, std::string message, ErrorContext ctx = {})
        : code_(code), message_(std::move(message)), ctx_(std::move(ctx)) {}
    bool ok() const { return code_ == ErrorCode::Ok; }
    explicit operator bool() const { return ok(); }
    ErrorCode code() const { return code_; }
    const std::string& message() const { return message_; }
    const ErrorContext& context() const { return ctx_; }
    static Status Ok() { return Status{}; }
private:
    ErrorCode code_ = ErrorCode::Ok;
    std::string message_;
    ErrorContext ctx_;
};

template <typename T>
class Result {
public:
    Result(T value) : value_(std::move(value)), status_(Status::Ok()) {}
    Result(Status status) : status_(std::move(status)) {}
    bool ok() const { return status_.ok(); }
    explicit operator bool() const { return ok(); }
    // Callers must check ok() first; dereferencing an empty value is UB.
    const T& value() const { assert(value_.has_value()); return *value_; }
    T& value() { assert(value_.has_value()); return *value_; }
    const Status& status() const { return status_; }
    T unwrap() { assert(value_.has_value()); return std::move(*value_); }
private:
    std::optional<T> value_;
    Status status_;
};

template <>
class Result<void> {
public:
    Result() : status_(Status::Ok()) {}
    Result(Status status) : status_(std::move(status)) {}
    bool ok() const { return status_.ok(); }
    explicit operator bool() const { return ok(); }
    const Status& status() const { return status_; }
private:
    Status status_;
};

} // namespace jet4