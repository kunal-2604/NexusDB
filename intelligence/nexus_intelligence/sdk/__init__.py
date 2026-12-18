"""NexusDB Python Client SDK (Phase 11)."""

from nexus_intelligence.sdk.client import (
    ClientConfig,
    CollectionHandle,
    DatabaseHandle,
    NexusClient,
)
from nexus_intelligence.sdk.exceptions import (
    AuthenticationError,
    AuthorizationError,
    ConflictError,
    NexusSdkError,
    NotFoundError,
    PayloadTooLargeError,
    RateLimitError,
    ServerError,
    TimeoutError,
    ValidationError,
)

__all__ = [
    "AuthenticationError",
    "AuthorizationError",
    "ClientConfig",
    "CollectionHandle",
    "ConflictError",
    "DatabaseHandle",
    "NexusClient",
    "NexusSdkError",
    "NotFoundError",
    "PayloadTooLargeError",
    "RateLimitError",
    "ServerError",
    "TimeoutError",
    "ValidationError",
]
