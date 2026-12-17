#pragma once

#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <variant>

namespace nexus {

enum class ErrorCode {
    Ok = 0,
    InvalidArgument,
    InvalidDocument,
    InvalidDocumentId,
    DuplicateDocumentId,
    DocumentNotFound,
    ImmutableField,
    InvalidUpdate,
    InvalidCollectionName,
    CollectionAlreadyExists,
    CollectionNotFound,
    InvalidMagic,
    UnsupportedFormatVersion,
    ChecksumMismatch,
    CorruptPage,
    PageFull,
    RecordTooLarge,
    RecordNotFound,
    StaleRecordId,
    IoError,
    FileNotFound,
    FileAlreadyExists,
    InvalidPageId,
    BufferPoolFull,
    PagePinned,
    CorruptRecord,
    DatabaseClosed,
    IndexAlreadyExists,
    IndexNotFound,
    UnsupportedIndexKeyType,
    DuplicateKey,
    InvalidIndexDefinition,
    InvalidQuery,
    UnsupportedOperator,
    QueryLimitExceeded,
    WalError,
    CorruptWal,
    TransactionError,
    NoActiveTransaction,
    TransactionAlreadyActive,
    SchemaValidationFailed,
    InvalidSchemaRule,
    InternalError,
};

[[nodiscard]] constexpr std::string_view to_string(ErrorCode code) noexcept {
    switch (code) {
        case ErrorCode::Ok:
            return "OK";
        case ErrorCode::InvalidArgument:
            return "INVALID_ARGUMENT";
        case ErrorCode::InvalidDocument:
            return "INVALID_DOCUMENT";
        case ErrorCode::InvalidDocumentId:
            return "INVALID_DOCUMENT_ID";
        case ErrorCode::DuplicateDocumentId:
            return "DUPLICATE_DOCUMENT_ID";
        case ErrorCode::DocumentNotFound:
            return "DOCUMENT_NOT_FOUND";
        case ErrorCode::ImmutableField:
            return "IMMUTABLE_FIELD";
        case ErrorCode::InvalidUpdate:
            return "INVALID_UPDATE";
        case ErrorCode::InvalidCollectionName:
            return "INVALID_COLLECTION_NAME";
        case ErrorCode::CollectionAlreadyExists:
            return "COLLECTION_ALREADY_EXISTS";
        case ErrorCode::CollectionNotFound:
            return "COLLECTION_NOT_FOUND";
        case ErrorCode::InvalidMagic:
            return "INVALID_MAGIC";
        case ErrorCode::UnsupportedFormatVersion:
            return "UNSUPPORTED_FORMAT_VERSION";
        case ErrorCode::ChecksumMismatch:
            return "CHECKSUM_MISMATCH";
        case ErrorCode::CorruptPage:
            return "CORRUPT_PAGE";
        case ErrorCode::PageFull:
            return "PAGE_FULL";
        case ErrorCode::RecordTooLarge:
            return "RECORD_TOO_LARGE";
        case ErrorCode::RecordNotFound:
            return "RECORD_NOT_FOUND";
        case ErrorCode::StaleRecordId:
            return "STALE_RECORD_ID";
        case ErrorCode::IoError:
            return "IO_ERROR";
        case ErrorCode::FileNotFound:
            return "FILE_NOT_FOUND";
        case ErrorCode::FileAlreadyExists:
            return "FILE_ALREADY_EXISTS";
        case ErrorCode::InvalidPageId:
            return "INVALID_PAGE_ID";
        case ErrorCode::BufferPoolFull:
            return "BUFFER_POOL_FULL";
        case ErrorCode::PagePinned:
            return "PAGE_PINNED";
        case ErrorCode::CorruptRecord:
            return "CORRUPT_RECORD";
        case ErrorCode::DatabaseClosed:
            return "DATABASE_CLOSED";
        case ErrorCode::IndexAlreadyExists:
            return "INDEX_ALREADY_EXISTS";
        case ErrorCode::IndexNotFound:
            return "INDEX_NOT_FOUND";
        case ErrorCode::UnsupportedIndexKeyType:
            return "UNSUPPORTED_INDEX_KEY_TYPE";
        case ErrorCode::DuplicateKey:
            return "DUPLICATE_KEY";
        case ErrorCode::InvalidIndexDefinition:
            return "INVALID_INDEX_DEFINITION";
        case ErrorCode::InvalidQuery:
            return "INVALID_QUERY";
        case ErrorCode::UnsupportedOperator:
            return "UNSUPPORTED_OPERATOR";
        case ErrorCode::QueryLimitExceeded:
            return "QUERY_LIMIT_EXCEEDED";
        case ErrorCode::WalError:
            return "WAL_ERROR";
        case ErrorCode::CorruptWal:
            return "CORRUPT_WAL";
        case ErrorCode::TransactionError:
            return "TRANSACTION_ERROR";
        case ErrorCode::NoActiveTransaction:
            return "NO_ACTIVE_TRANSACTION";
        case ErrorCode::TransactionAlreadyActive:
            return "TRANSACTION_ALREADY_ACTIVE";
        case ErrorCode::SchemaValidationFailed:
            return "SCHEMA_VALIDATION_FAILED";
        case ErrorCode::InvalidSchemaRule:
            return "INVALID_SCHEMA_RULE";
        case ErrorCode::InternalError:
            return "INTERNAL_ERROR";
    }
    return "UNKNOWN_ERROR";
}

struct Error {
    ErrorCode code{ErrorCode::InternalError};
    std::string message;
    std::string detail;

    [[nodiscard]] std::string format() const;

    [[nodiscard]] friend bool operator==(const Error& lhs, const Error& rhs) = default;
};

template <typename T>
class Result {
public:
    Result(const T& value) : storage_(value) {}
    Result(T&& value) : storage_(std::move(value)) {}
    Result(const Error& error) : storage_(error) {}
    Result(Error&& error) : storage_(std::move(error)) {}

    [[nodiscard]] bool ok() const noexcept {
        return std::holds_alternative<T>(storage_);
    }

    [[nodiscard]] bool has_value() const noexcept {
        return ok();
    }

    [[nodiscard]] explicit operator bool() const noexcept {
        return ok();
    }

    [[nodiscard]] const T& value() const& {
        return std::get<T>(storage_);
    }

    [[nodiscard]] T& value() & {
        return std::get<T>(storage_);
    }

    [[nodiscard]] T&& value() && {
        return std::get<T>(std::move(storage_));
    }

    [[nodiscard]] const Error& error() const& {
        return std::get<Error>(storage_);
    }

    template <typename U>
    [[nodiscard]] T value_or(U&& fallback) const& {
        if (ok()) {
            return std::get<T>(storage_);
        }
        return static_cast<T>(std::forward<U>(fallback));
    }

private:
    std::variant<T, Error> storage_;
};

template <>
class Result<void> {
public:
    Result() noexcept = default;
    Result(const Error& error) : error_(error) {}
    Result(Error&& error) : error_(std::move(error)) {}

    [[nodiscard]] static Result<void> success() noexcept {
        return Result<void>{};
    }

    [[nodiscard]] bool ok() const noexcept {
        return !error_.has_value();
    }

    [[nodiscard]] bool has_value() const noexcept {
        return ok();
    }

    [[nodiscard]] explicit operator bool() const noexcept {
        return ok();
    }

    [[nodiscard]] const Error& error() const& {
        return *error_;
    }

private:
    std::optional<Error> error_;
};

using Status = Result<void>;

[[nodiscard]] inline Error make_error(ErrorCode code, std::string message, std::string detail = {}) {
    return Error{code, std::move(message), std::move(detail)};
}

}  // namespace nexus
