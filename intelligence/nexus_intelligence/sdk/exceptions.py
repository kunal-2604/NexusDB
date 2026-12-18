"""Typed exceptions for the NexusDB Python SDK."""

from __future__ import annotations


class NexusSdkError(Exception):
    """Base exception raised by the NexusDB Python SDK."""

    def __init__(
        self,
        message: str,
        *,
        code: str = "SDK_ERROR",
        status_code: int = 0,
        detail: str = "",
    ) -> None:
        self.code = code
        self.message = message
        self.status_code = status_code
        self.detail = detail
        full = f"[{code}] {message}" if not detail else f"[{code}] {message} ({detail})"
        super().__init__(full)


class AuthenticationError(NexusSdkError):
    """Raised on HTTP 401 when credentials are missing or invalid."""


class AuthorizationError(NexusSdkError):
    """Raised on HTTP 403 when the caller lacks required role or scope permissions."""


class NotFoundError(NexusSdkError):
    """Raised on HTTP 404 when a database, collection, document, or job does not exist."""


class ConflictError(NexusSdkError):
    """Raised on HTTP 409 for duplicate IDs, names, or conflicting states."""


class ValidationError(NexusSdkError):
    """Raised on HTTP 400 or 422 when input validation or enforced schema rules fail."""


class PayloadTooLargeError(NexusSdkError):
    """Raised on HTTP 413 when the request payload exceeds server limits."""


class RateLimitError(NexusSdkError):
    """Raised on HTTP 429 when caller rate limit is exceeded."""


class TimeoutError(NexusSdkError):  # noqa: A001
    """Raised when an HTTP request times out waiting for the server."""


class ServerError(NexusSdkError):
    """Raised on HTTP 5xx server or transport failures."""


def error_from_http(
    status_code: int,
    code: str,
    message: str,
    detail: str = "",
) -> NexusSdkError:
    """Map server HTTP error code and machine code to a typed SDK exception."""
    kwargs = {"code": code, "status_code": status_code, "detail": detail}
    if status_code == 401:
        return AuthenticationError(message, **kwargs)
    if status_code == 403:
        return AuthorizationError(message, **kwargs)
    if status_code == 404:
        return NotFoundError(message, **kwargs)
    if status_code == 409:
        return ConflictError(message, **kwargs)
    if status_code in (400, 422):
        return ValidationError(message, **kwargs)
    if status_code == 413:
        return PayloadTooLargeError(message, **kwargs)
    if status_code == 429:
        return RateLimitError(message, **kwargs)
    if status_code == 408:
        return TimeoutError(message, **kwargs)
    if status_code >= 500:
        return ServerError(message, **kwargs)
    return NexusSdkError(message, **kwargs)
