"""Data models and typed exceptions for NexusDB semantic search."""

from __future__ import annotations

from dataclasses import dataclass, field
from typing import Any


class SemanticError(RuntimeError):
    """Base error for semantic indexing and vector retrieval failures."""


class ProviderUnavailableError(SemanticError):
    """Raised when an embedding provider is unreachable, misconfigured, or offline."""


class DimensionMismatchError(SemanticError):
    """Raised when a vector dimension does not match the semantic index configuration."""


class ModelVersionMismatchError(SemanticError):
    """Raised when query or upsert model/version differs from the stored index version."""


@dataclass(frozen=True, slots=True)
class EmbeddingIndexConfig:
    """Metadata describing the embedding space for one collection."""

    database: str
    collection: str
    model_id: str
    model_version: str
    dimension: int
    text_fields: tuple[str, ...] = ()
    metric: str = "cosine"

    def to_dict(self) -> dict[str, Any]:
        return {
            "database": self.database,
            "collection": self.collection,
            "model_id": self.model_id,
            "model_version": self.model_version,
            "dimension": self.dimension,
            "text_fields": list(self.text_fields),
            "metric": self.metric,
        }

    @classmethod
    def from_dict(cls, data: dict[str, Any]) -> EmbeddingIndexConfig:
        return cls(
            database=str(data["database"]),
            collection=str(data["collection"]),
            model_id=str(data["model_id"]),
            model_version=str(data["model_version"]),
            dimension=int(data["dimension"]),
            text_fields=tuple(str(x) for x in data.get("text_fields", [])),
            metric=str(data.get("metric", "cosine")),
        )


@dataclass(slots=True)
class EmbeddingRecord:
    """Single persisted embedding vector tied to one logical document ID."""

    doc_id: str
    vector: list[float]
    content_hash: str
    model_id: str
    model_version: str
    updated_at: str

    def to_dict(self) -> dict[str, Any]:
        return {
            "doc_id": self.doc_id,
            "vector": self.vector,
            "content_hash": self.content_hash,
            "model_id": self.model_id,
            "model_version": self.model_version,
            "updated_at": self.updated_at,
        }

    @classmethod
    def from_dict(cls, data: dict[str, Any]) -> EmbeddingRecord:
        return cls(
            doc_id=str(data["doc_id"]),
            vector=[float(v) for v in data["vector"]],
            content_hash=str(data["content_hash"]),
            model_id=str(data["model_id"]),
            model_version=str(data["model_version"]),
            updated_at=str(data.get("updated_at", "")),
        )


@dataclass(slots=True)
class SemanticHit:
    """Verified semantic search result joined with authoritative DB document."""

    doc_id: str
    score: float
    document: dict[str, Any]
    stale_refreshed: bool = False
    model_id: str = ""
    model_version: str = ""

    def to_dict(self) -> dict[str, Any]:
        return {
            "doc_id": self.doc_id,
            "score": round(self.score, 6),
            "document": self.document,
            "stale_refreshed": self.stale_refreshed,
            "model_id": self.model_id,
            "model_version": self.model_version,
        }


@dataclass(slots=True)
class SemanticSearchResult:
    """Complete result envelope returned from hybrid semantic search."""

    database: str
    collection: str
    query: str
    hits: list[SemanticHit]
    total_candidates: int
    purged_deleted: int
    refreshed_stale: int
    invalidated_stale: int
    model_id: str
    model_version: str
    dimension: int
    latency_ms: float

    def to_dict(self) -> dict[str, Any]:
        return {
            "database": self.database,
            "collection": self.collection,
            "query": self.query,
            "hits": [h.to_dict() for h in self.hits],
            "hit_count": len(self.hits),
            "total_candidates": self.total_candidates,
            "purged_deleted": self.purged_deleted,
            "refreshed_stale": self.refreshed_stale,
            "invalidated_stale": self.invalidated_stale,
            "model_id": self.model_id,
            "model_version": self.model_version,
            "dimension": self.dimension,
            "latency_ms": round(self.latency_ms, 3),
        }


@dataclass(frozen=True, slots=True)
class SemanticIndexStats:
    """Summary metadata for a collection's semantic index."""

    database: str
    collection: str
    indexed: bool
    model_id: str = ""
    model_version: str = ""
    dimension: int = 0
    vector_count: int = 0
    text_fields: list[str] = field(default_factory=list)
    updated_at: str = ""

    def to_dict(self) -> dict[str, Any]:
        return {
            "database": self.database,
            "collection": self.collection,
            "indexed": self.indexed,
            "model_id": self.model_id,
            "model_version": self.model_version,
            "dimension": self.dimension,
            "vector_count": self.vector_count,
            "text_fields": self.text_fields,
            "updated_at": self.updated_at,
        }
