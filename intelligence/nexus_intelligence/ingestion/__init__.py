"""NEXUS DB Autonomous Data Ingestion package (Phase 09)."""

from nexus_intelligence.ingestion.adapters import (
    CsvAdapter,
    JsonArrayAdapter,
    JsonlAdapter,
    RestSourceAdapter,
    SourceAdapter,
)
from nexus_intelligence.ingestion.engine_client import NexusEngineClient, resolve_nexus_db_binary
from nexus_intelligence.ingestion.manager import IngestionManager, create_file_adapter
from nexus_intelligence.ingestion.models import (
    IdempotencyPolicy,
    IngestionJob,
    IngestionStatus,
    PreviewReport,
    RejectedRecord,
    SourceRecord,
    SourceType,
)
from nexus_intelligence.ingestion.normalizer import normalize_document, normalize_scalar_string

__all__ = [
    "CsvAdapter",
    "IdempotencyPolicy",
    "IngestionJob",
    "IngestionManager",
    "IngestionStatus",
    "JsonArrayAdapter",
    "JsonlAdapter",
    "NexusEngineClient",
    "PreviewReport",
    "RejectedRecord",
    "RestSourceAdapter",
    "SourceAdapter",
    "SourceRecord",
    "SourceType",
    "create_file_adapter",
    "normalize_document",
    "normalize_scalar_string",
    "resolve_nexus_db_binary",
]
