"""Semantic search subsystem for NexusDB (Phase 12)."""

from nexus_intelligence.semantic.models import (
    DimensionMismatchError,
    EmbeddingIndexConfig,
    EmbeddingRecord,
    ModelVersionMismatchError,
    ProviderUnavailableError,
    SemanticError,
    SemanticHit,
    SemanticIndexStats,
    SemanticSearchResult,
)
from nexus_intelligence.semantic.providers import (
    EmbeddingProvider,
    HttpEmbeddingProvider,
    LocalHashEmbeddingProvider,
    build_embedding_provider,
)
from nexus_intelligence.semantic.service import (
    AuthoritativeStoreAdapter,
    GatewayStoreAdapter,
    SemanticSearchService,
)
from nexus_intelligence.semantic.store import (
    SemanticIndexStore,
    compute_content_hash,
    extract_canonical_text,
    matches_metadata_filter,
)

__all__ = [
    "AuthoritativeStoreAdapter",
    "DimensionMismatchError",
    "EmbeddingIndexConfig",
    "EmbeddingProvider",
    "EmbeddingRecord",
    "GatewayStoreAdapter",
    "HttpEmbeddingProvider",
    "LocalHashEmbeddingProvider",
    "ModelVersionMismatchError",
    "ProviderUnavailableError",
    "SemanticError",
    "SemanticHit",
    "SemanticIndexStats",
    "SemanticIndexStore",
    "SemanticSearchResult",
    "SemanticSearchService",
    "build_embedding_provider",
    "compute_content_hash",
    "extract_canonical_text",
    "matches_metadata_filter",
]
