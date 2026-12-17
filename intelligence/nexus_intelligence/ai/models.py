"""Structured contracts, safety limits, permissions, and audit models for Phase 10 AI layer."""

from __future__ import annotations

from dataclasses import dataclass, field
from enum import StrEnum
from typing import Any

SUPPORTED_FILTER_OPERATORS: frozenset[str] = frozenset(
    {"$eq", "$ne", "$gt", "$gte", "$lt", "$lte", "$in", "$and", "$or", "$exists"}
)
READ_ONLY_OPERATIONS: frozenset[str] = frozenset({"find", "explain"})
WRITE_OPERATIONS: frozenset[str] = frozenset({"insert", "update", "delete"})


class ProviderMode(StrEnum):
    """Configured AI provider modes."""

    NONE = "none"
    MOCK = "mock"
    OPENAI_COMPATIBLE = "openai"


@dataclass(frozen=True, slots=True)
class QuerySafetyLimits:
    """Hard resource bounds enforced independently of LLM suggestions."""

    max_limit: int = 100
    max_skip: int = 10000
    max_filter_depth: int = 4
    max_filter_terms: int = 20
    max_repair_attempts: int = 2
    timeout_seconds: float = 15.0


@dataclass(frozen=True, slots=True)
class UserPermissions:
    """Independent authorization policy never controlled by prompt text or document contents."""

    allowed_collections: frozenset[str] | None = None
    allow_writes: bool = False
    redacted_fields: frozenset[str] = frozenset(
        {"password", "passwd", "secret", "token", "api_key", "ssn", "credit_card"}
    )


@dataclass(slots=True)
class StructuredQueryProposal:
    """Validated structured query contract produced by the AI planner."""

    collection: str
    operation: str = "find"
    filter: dict[str, Any] = field(default_factory=dict)
    projection: dict[str, int] = field(default_factory=dict)
    sort: dict[str, int] = field(default_factory=dict)
    limit: int = 20
    skip: int = 0
    is_write: bool = False
    reasoning_summary: str = ""
    confidence: float = 0.0

    def to_engine_query(self) -> dict[str, Any]:
        """Convert to C++ `QueryEngine` JSON contract (excludes LLM metadata fields)."""
        payload: dict[str, Any] = {
            "collection": self.collection,
            "operation": self.operation,
            "filter": self.filter,
            "limit": self.limit,
            "skip": self.skip,
        }
        if self.projection:
            payload["projection"] = self.projection
        if self.sort:
            payload["sort"] = self.sort
        return payload


@dataclass(slots=True)
class AiUsageMetrics:
    """Observability and prompt/provider telemetry excluding secrets/API keys."""

    provider_name: str
    model_name: str
    prompt_version: str
    repair_attempts: int = 0
    latency_ms: float = 0.0
    prompt_tokens: int = 0
    completion_tokens: int = 0
    status: str = "ok"
    error_summary: str | None = None

    def to_dict(self) -> dict[str, Any]:
        """Serialize observability metrics to JSON-safe dict."""
        return {
            "provider_name": self.provider_name,
            "model_name": self.model_name,
            "prompt_version": self.prompt_version,
            "repair_attempts": self.repair_attempts,
            "latency_ms": round(self.latency_ms, 2),
            "prompt_tokens": self.prompt_tokens,
            "completion_tokens": self.completion_tokens,
            "status": self.status,
            "error_summary": self.error_summary,
        }


@dataclass(slots=True)
class AiQueryResult:
    """Complete audited result of a natural-language query workflow."""

    question: str
    proposal: StructuredQueryProposal
    validation_errors: list[str]
    documents: list[dict[str, Any]]
    engine_telemetry: dict[str, Any]
    explanation: str
    usage: AiUsageMetrics

    def to_dict(self) -> dict[str, Any]:
        """Serialize result cleanly for CLI or API consumption."""
        return {
            "question": self.question,
            "structured_query": self.proposal.to_engine_query(),
            "reasoning_summary": self.proposal.reasoning_summary,
            "confidence": self.proposal.confidence,
            "validation_errors": self.validation_errors,
            "documents": self.documents,
            "engine_telemetry": self.engine_telemetry,
            "explanation": self.explanation,
            "usage": self.usage.to_dict(),
        }


@dataclass(slots=True)
class SchemaMappingProposal:
    """Non-destructive schema field-mapping suggestion requiring explicit user approval."""

    source_field: str
    target_field: str
    confidence: float
    reasoning: str
    evidence_refs: list[str]
    requires_approval: bool = True

    def to_dict(self) -> dict[str, Any]:
        """Serialize mapping proposal."""
        return {
            "source_field": self.source_field,
            "target_field": self.target_field,
            "confidence": self.confidence,
            "reasoning": self.reasoning,
            "evidence_refs": self.evidence_refs,
            "requires_approval": self.requires_approval,
        }


@dataclass(slots=True)
class SchemaIntelligenceReport:
    """Structured AI/deterministic schema analysis, drift explanation, and mapping proposals."""

    collection: str
    drift_explanations: list[dict[str, Any]]
    suspicious_patterns: list[dict[str, Any]]
    mapping_proposals: list[SchemaMappingProposal]
    usage: AiUsageMetrics

    def to_dict(self) -> dict[str, Any]:
        """Serialize schema intelligence report."""
        return {
            "collection": self.collection,
            "drift_explanations": self.drift_explanations,
            "suspicious_patterns": self.suspicious_patterns,
            "mapping_proposals": [m.to_dict() for m in self.mapping_proposals],
            "usage": self.usage.to_dict(),
        }
