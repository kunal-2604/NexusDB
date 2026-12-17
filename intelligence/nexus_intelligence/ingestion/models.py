"""Data models for autonomous ingestion jobs, previews, and rejections."""

from __future__ import annotations

from dataclasses import dataclass, field
from enum import StrEnum
from typing import Any


class IngestionStatus(StrEnum):
    """Lifecycle states for a bounded ingestion job."""

    QUEUED = "queued"
    RUNNING = "running"
    COMPLETED = "completed"
    FAILED = "failed"
    CANCELLED = "cancelled"


class SourceType(StrEnum):
    """Supported ingestion source adapter types."""

    CSV = "csv"
    JSON_ARRAY = "json_array"
    JSONL = "jsonl"
    REST = "rest"


class IdempotencyPolicy(StrEnum):
    """Duplicate document handling behavior during ingestion and retries."""

    SKIP_EXISTING = "skip"
    FAIL_ON_DUPLICATE = "fail"


@dataclass(slots=True)
class SourceRecord:
    """Single streamed candidate row or parse error emitted by a source adapter."""

    row_number: int
    document: dict[str, Any] | None = None
    parse_error: str | None = None


@dataclass(slots=True)
class RejectedRecord:
    """Compact rejection entry recorded without full document payloads or secrets."""

    source_row: int
    document_id: str | None
    error_code: str
    message: str
    detail: str = ""

    def to_dict(self) -> dict[str, Any]:
        """Serialize rejection record to JSON-compatible dictionary."""
        return {
            "source_row": self.source_row,
            "document_id": self.document_id,
            "error_code": self.error_code,
            "message": self.message,
            "detail": self.detail,
        }


@dataclass(slots=True)
class PreviewReport:
    """Non-mutating pre-import schema, validation, and drift preview."""

    source_type: SourceType
    source_name: str
    collection: str
    sample_size: int
    malformed_sample_count: int
    proposed_schema: dict[str, Any]
    validation: dict[str, Any]
    predicted_drift: list[dict[str, Any]]
    parse_errors: list[dict[str, Any]] = field(default_factory=list)
    requires_approval: bool = True

    def to_dict(self) -> dict[str, Any]:
        """Serialize preview report to JSON-compatible dictionary."""
        return {
            "source_type": str(self.source_type),
            "source_name": self.source_name,
            "collection": self.collection,
            "sample_size": self.sample_size,
            "malformed_sample_count": self.malformed_sample_count,
            "proposed_schema": self.proposed_schema,
            "validation": self.validation,
            "predicted_drift": self.predicted_drift,
            "parse_errors": self.parse_errors,
            "requires_approval": self.requires_approval,
        }


@dataclass(slots=True)
class IngestionJob:
    """Persistent auditable status and counters for one ingestion job."""

    job_id: str
    collection: str
    source_type: SourceType
    source_name: str
    status: IngestionStatus = IngestionStatus.QUEUED
    batch_size: int = 500
    total_read: int = 0
    processed_count: int = 0
    accepted_count: int = 0
    rejected_count: int = 0
    skipped_duplicate_count: int = 0
    warning_count: int = 0
    batch_count: int = 0
    started_at: str | None = None
    ended_at: str | None = None
    error_summary: str | None = None
    report_reference: str | None = None
    idempotency_policy: IdempotencyPolicy = IdempotencyPolicy.SKIP_EXISTING
    idempotency_key: str | None = None
    schema_version: int = 0

    def to_dict(self) -> dict[str, Any]:
        """Serialize job metadata to JSON-compatible dictionary (excludes secrets/payloads)."""
        return {
            "job_id": self.job_id,
            "collection": self.collection,
            "source_type": str(self.source_type),
            "source_name": self.source_name,
            "status": str(self.status),
            "batch_size": self.batch_size,
            "total_read": self.total_read,
            "processed_count": self.processed_count,
            "accepted_count": self.accepted_count,
            "rejected_count": self.rejected_count,
            "skipped_duplicate_count": self.skipped_duplicate_count,
            "warning_count": self.warning_count,
            "batch_count": self.batch_count,
            "started_at": self.started_at,
            "ended_at": self.ended_at,
            "error_summary": self.error_summary,
            "report_reference": self.report_reference,
            "idempotency_policy": str(self.idempotency_policy),
            "idempotency_key": self.idempotency_key,
            "schema_version": self.schema_version,
        }

    @classmethod
    def from_dict(cls, data: dict[str, Any]) -> IngestionJob:
        """Rehydrate an IngestionJob from persisted JSON metadata."""
        return cls(
            job_id=str(data["job_id"]),
            collection=str(data["collection"]),
            source_type=SourceType(data["source_type"]),
            source_name=str(data["source_name"]),
            status=IngestionStatus(data["status"]),
            batch_size=int(data.get("batch_size", 500)),
            total_read=int(data.get("total_read", 0)),
            processed_count=int(data.get("processed_count", 0)),
            accepted_count=int(data.get("accepted_count", 0)),
            rejected_count=int(data.get("rejected_count", 0)),
            skipped_duplicate_count=int(data.get("skipped_duplicate_count", 0)),
            warning_count=int(data.get("warning_count", 0)),
            batch_count=int(data.get("batch_count", 0)),
            started_at=data.get("started_at"),
            ended_at=data.get("ended_at"),
            error_summary=data.get("error_summary"),
            report_reference=data.get("report_reference"),
            idempotency_policy=IdempotencyPolicy(data.get("idempotency_policy", "skip")),
            idempotency_key=data.get("idempotency_key"),
            schema_version=int(data.get("schema_version", 0)),
        )
