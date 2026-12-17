"""Auditable, bounded-memory ingestion job manager with preview and retry idempotency."""

from __future__ import annotations

import json
import os
import threading
import uuid
from collections.abc import Callable
from datetime import UTC, datetime
from pathlib import Path
from typing import Any

from nexus_intelligence.ingestion.adapters import (
    CsvAdapter,
    JsonArrayAdapter,
    JsonlAdapter,
    SourceAdapter,
)
from nexus_intelligence.ingestion.engine_client import NexusEngineClient
from nexus_intelligence.ingestion.models import (
    IdempotencyPolicy,
    IngestionJob,
    IngestionStatus,
    PreviewReport,
    RejectedRecord,
    SourceType,
)
from nexus_intelligence.ingestion.normalizer import normalize_document


def _utc_now_iso() -> str:
    return datetime.now(UTC).strftime("%Y-%m-%dT%H:%M:%SZ")


def create_file_adapter(
    source_path: str | Path,
    *,
    source_type: SourceType | None = None,
) -> SourceAdapter:
    """Construct the matching streaming adapter from file path or explicit source_type."""
    path = Path(source_path)
    resolved = source_type
    if resolved is None:
        suffix = path.suffix.lower()
        if suffix == ".csv":
            resolved = SourceType.CSV
        elif suffix == ".jsonl":
            resolved = SourceType.JSONL
        elif suffix == ".json":
            resolved = SourceType.JSON_ARRAY
        else:
            raise ValueError(f"Cannot infer source format from extension '{suffix}'")

    if resolved == SourceType.CSV:
        return CsvAdapter(path)
    if resolved == SourceType.JSONL:
        return JsonlAdapter(path)
    if resolved == SourceType.JSON_ARRAY:
        return JsonArrayAdapter(path)
    raise ValueError(f"Unsupported file adapter source type: {resolved}")


class IngestionManager:
    """Orchestrates preview, streaming batch writes, cancellation, and persisted job reports."""

    def __init__(
        self,
        db_dir: str | Path,
        *,
        db_name: str = "nexus_db",
        engine_bin: str | Path | None = None,
    ) -> None:
        self._db_dir = Path(db_dir)
        self._db_name = db_name
        self._engine_bin = engine_bin
        self._jobs_dir = self._db_dir / "ingestion_jobs"
        self._lock = threading.Lock()
        self._cancelled_jobs: set[str] = set()

    def _client(self) -> NexusEngineClient:
        return NexusEngineClient(
            self._db_dir,
            db_name=self._db_name,
            engine_bin=self._engine_bin,
        )

    def _job_path(self, job_id: str) -> Path:
        return self._jobs_dir / f"{job_id}.json"

    def _rejections_path(self, job_id: str) -> Path:
        return self._jobs_dir / f"{job_id}_rejections.jsonl"

    def _save_job(self, job: IngestionJob) -> None:
        self._jobs_dir.mkdir(parents=True, exist_ok=True)
        tmp = self._jobs_dir / f"{job.job_id}.json.tmp"
        final = self._job_path(job.job_id)
        tmp.write_text(json.dumps(job.to_dict(), indent=2), encoding="utf-8")
        os.replace(tmp, final)

    def get_job(self, job_id: str) -> IngestionJob:
        """Load persisted job status and counters from disk."""
        path = self._job_path(job_id)
        if not path.is_file():
            raise FileNotFoundError(f"Ingestion job '{job_id}' not found")
        return IngestionJob.from_dict(json.loads(path.read_text(encoding="utf-8")))

    def list_jobs(self) -> list[IngestionJob]:
        """List all persisted ingestion jobs ordered by job_id."""
        if not self._jobs_dir.is_dir():
            return []
        jobs: list[IngestionJob] = []
        for path in sorted(self._jobs_dir.glob("*.json")):
            jobs.append(IngestionJob.from_dict(json.loads(path.read_text(encoding="utf-8"))))
        return jobs

    def load_rejections(self, job_id: str, *, limit: int = 1000) -> list[dict[str, Any]]:
        """Read up to `limit` compact rejection records for `job_id`."""
        path = self._rejections_path(job_id)
        if not path.is_file():
            return []
        out: list[dict[str, Any]] = []
        with path.open("r", encoding="utf-8") as fh:
            for line in fh:
                if len(out) >= limit:
                    break
                stripped = line.strip()
                if stripped:
                    out.append(json.loads(stripped))
        return out

    def cancel_job(self, job_id: str) -> None:
        """Request cooperative cancellation before the next batch starts."""
        with self._lock:
            self._cancelled_jobs.add(job_id)

    def _is_cancelled(self, job_id: str) -> bool:
        with self._lock:
            return job_id in self._cancelled_jobs

    def preview(
        self,
        source: SourceAdapter,
        collection: str,
        *,
        sample_limit: int = 100,
        coerce_strings: bool | None = None,
        idempotency_key: str | None = None,
        requires_approval: bool = True,
    ) -> PreviewReport:
        """Stream a bounded sample, normalize it, and run non-mutating schema/drift preview."""
        if sample_limit <= 0:
            raise ValueError("sample_limit must be positive")

        should_coerce = source.default_coerce_strings if coerce_strings is None else coerce_strings
        candidates: list[dict[str, Any]] = []
        parse_errors: list[dict[str, Any]] = []
        malformed_count = 0

        for idx, rec in enumerate(source.stream()):
            if idx >= sample_limit:
                break
            if rec.parse_error is not None or rec.document is None:
                malformed_count += 1
                if len(parse_errors) < 25:
                    parse_errors.append(
                        {"row_number": rec.row_number, "error": rec.parse_error or "Empty document"}
                    )
                continue
            try:
                norm = normalize_document(
                    rec.document,
                    coerce_strings=should_coerce,
                    idempotency_key=idempotency_key,
                    row_number=rec.row_number,
                )
                candidates.append(norm)
            except Exception as exc:
                malformed_count += 1
                if len(parse_errors) < 25:
                    parse_errors.append({"row_number": rec.row_number, "error": str(exc)})

        with self._client() as engine:
            raw_preview = engine.preview_ingest(collection, candidates)

        return PreviewReport(
            source_type=source.source_type,
            source_name=source.source_name,
            collection=collection,
            sample_size=len(candidates),
            malformed_sample_count=malformed_count,
            proposed_schema=raw_preview.get("proposed_schema", {}),
            validation=raw_preview.get("validation", {}),
            predicted_drift=raw_preview.get("predicted_drift", []),
            parse_errors=parse_errors + list(raw_preview.get("parse_errors", [])),
            requires_approval=requires_approval,
        )

    def run_job(
        self,
        source: SourceAdapter,
        collection: str,
        *,
        batch_size: int = 500,
        job_id: str | None = None,
        idempotency_policy: IdempotencyPolicy = IdempotencyPolicy.SKIP_EXISTING,
        idempotency_key: str | None = None,
        coerce_strings: bool | None = None,
        cancel_check: Callable[[], bool] | None = None,
        on_batch: Callable[[IngestionJob], None] | None = None,
    ) -> IngestionJob:
        """Stream a source in bounded batches with partial-success accounting and job logs."""
        if batch_size <= 0:
            raise ValueError("batch_size must be positive")

        resolved_job_id = job_id or f"job_{uuid.uuid4().hex[:12]}"
        rej_path = self._rejections_path(resolved_job_id)
        self._jobs_dir.mkdir(parents=True, exist_ok=True)
        # Clear any prior rejection log for this exact job_id.
        if rej_path.exists():
            rej_path.unlink()

        job = IngestionJob(
            job_id=resolved_job_id,
            collection=collection,
            source_type=source.source_type,
            source_name=source.source_name,
            status=IngestionStatus.QUEUED,
            batch_size=batch_size,
            idempotency_policy=idempotency_policy,
            idempotency_key=idempotency_key,
            report_reference=str(rej_path),
        )
        self._save_job(job)

        job.status = IngestionStatus.RUNNING
        job.started_at = _utc_now_iso()
        self._save_job(job)

        should_coerce = source.default_coerce_strings if coerce_strings is None else coerce_strings
        batch_docs: list[dict[str, Any]] = []
        batch_rows: list[int] = []

        try:
            with self._client() as engine, rej_path.open("a", encoding="utf-8") as rej_fh:
                engine.ensure_collection(collection)

                def flush_batch() -> bool:
                    if not batch_docs:
                        return True
                    if self._is_cancelled(job.job_id) or (
                        cancel_check is not None and cancel_check()
                    ):
                        job.status = IngestionStatus.CANCELLED
                        return False

                    rep = engine.batch_insert(
                        collection,
                        batch_docs,
                        idempotency=idempotency_policy,
                    )
                    job.batch_count += 1
                    job.processed_count += len(batch_docs)
                    job.accepted_count += int(rep.get("inserted", 0))
                    job.skipped_duplicate_count += int(rep.get("skipped_duplicates", 0))
                    job.rejected_count += int(rep.get("rejected_count", 0))
                    job.warning_count += int(rep.get("warning_count", 0))
                    job.schema_version = int(rep.get("schema_version", job.schema_version))

                    for item in rep.get("rejected", []):
                        b_idx = int(item.get("batch_index", 0))
                        src_row = batch_rows[b_idx] if 0 <= b_idx < len(batch_rows) else -1
                        rej = RejectedRecord(
                            source_row=src_row,
                            document_id=item.get("id"),
                            error_code=str(item.get("error_code", "ENGINE_ERROR")),
                            message=str(item.get("message", "")),
                            detail=str(item.get("detail", "")),
                        )
                        rej_fh.write(json.dumps(rej.to_dict(), ensure_ascii=False) + "\n")

                    batch_docs.clear()
                    batch_rows.clear()
                    rej_fh.flush()
                    self._save_job(job)
                    if on_batch is not None:
                        on_batch(job)
                    return True

                for rec in source.stream():
                    if self._is_cancelled(job.job_id) or (
                        cancel_check is not None and cancel_check()
                    ):
                        job.status = IngestionStatus.CANCELLED
                        break

                    job.total_read += 1
                    if rec.parse_error is not None or rec.document is None:
                        job.processed_count += 1
                        job.rejected_count += 1
                        rej = RejectedRecord(
                            source_row=rec.row_number,
                            document_id=None,
                            error_code="PARSE_ERROR",
                            message=rec.parse_error or "Empty document",
                        )
                        rej_fh.write(json.dumps(rej.to_dict(), ensure_ascii=False) + "\n")
                        continue

                    try:
                        norm = normalize_document(
                            rec.document,
                            coerce_strings=should_coerce,
                            idempotency_key=idempotency_key,
                            row_number=rec.row_number,
                        )
                    except Exception as exc:
                        job.processed_count += 1
                        job.rejected_count += 1
                        rej = RejectedRecord(
                            source_row=rec.row_number,
                            document_id=(
                                rec.document.get("_id")
                                if isinstance(rec.document.get("_id"), str)
                                else None
                            ),
                            error_code="NORMALIZATION_ERROR",
                            message=str(exc),
                        )
                        rej_fh.write(json.dumps(rej.to_dict(), ensure_ascii=False) + "\n")
                        continue

                    batch_docs.append(norm)
                    batch_rows.append(rec.row_number)

                    if len(batch_docs) >= batch_size and not flush_batch():
                        break

                if job.status == IngestionStatus.RUNNING:
                    if not flush_batch():
                        pass
                    if job.status == IngestionStatus.RUNNING:
                        job.status = IngestionStatus.COMPLETED

        except Exception as exc:
            job.status = IngestionStatus.FAILED
            job.error_summary = str(exc)
            job.ended_at = _utc_now_iso()
            self._save_job(job)
            raise

        job.ended_at = _utc_now_iso()
        if job.status == IngestionStatus.CANCELLED:
            job.error_summary = "Cancelled prior to completing all batches"
        elif job.rejected_count > 0:
            job.error_summary = f"Completed with {job.rejected_count} rejected record(s)"
        self._save_job(job)
        return job
