"""Unified HTTP API Gateway unifying C++ `nexus_server` with Python Ingestion & AI routes."""

from __future__ import annotations

import csv
import io
import json
import mimetypes
import os
import threading
import time
import urllib.error
import urllib.parse
import urllib.request
import uuid
from collections import deque
from datetime import UTC, datetime
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer
from pathlib import Path
from typing import Any

from nexus_intelligence.agent.orchestrator import AgentLimits, AgentOrchestrator
from nexus_intelligence.agent.recommender import IndexRecommender
from nexus_intelligence.agent.tools import (
    DEFAULT_READ_ONLY_TOOLS,
    GatewayAgentToolBackend,
)
from nexus_intelligence.ai.context_builder import (
    PROMPT_VERSION,
    SYSTEM_QUERY_POLICY,
    SYSTEM_SCHEMA_POLICY,
    SchemaContextBuilder,
)
from nexus_intelligence.ai.models import (
    AiQueryResult,
    AiUsageMetrics,
    QuerySafetyLimits,
    SchemaIntelligenceReport,
    SchemaMappingProposal,
    StructuredQueryProposal,
    UserPermissions,
)
from nexus_intelligence.ai.providers import GroqProvider, LLMProvider, ProviderError
from nexus_intelligence.ai.service import _summarize_with_real_telemetry
from nexus_intelligence.ai.validator import ProposalValidationError, QueryProposalValidator
from nexus_intelligence.ingestion.manager import create_file_adapter
from nexus_intelligence.ingestion.models import (
    IdempotencyPolicy,
    IngestionJob,
    IngestionStatus,
    RejectedRecord,
    SourceRecord,
    SourceType,
)
from nexus_intelligence.ingestion.normalizer import normalize_document
from nexus_intelligence.semantic.models import (
    DimensionMismatchError,
    ModelVersionMismatchError,
    ProviderUnavailableError,
    SemanticError,
)
from nexus_intelligence.semantic.providers import (
    EmbeddingProvider,
    LocalHashEmbeddingProvider,
    build_embedding_provider,
)
from nexus_intelligence.semantic.service import GatewayStoreAdapter, SemanticSearchService
from nexus_intelligence.semantic.store import SemanticIndexStore


def _utc_now_iso() -> str:
    return datetime.now(UTC).strftime("%Y-%m-%dT%H:%M:%SZ")


def _quote(seg: str) -> str:
    return urllib.parse.quote(seg, safe="")


def _safe_error_json(code: str, message: str, detail: str = "") -> bytes:
    err: dict[str, str] = {"code": code, "message": message}
    if detail and "\\" not in detail and "/" not in detail and ":" not in detail:
        err["detail"] = detail
    return json.dumps({"error": err}).encode("utf-8")


class EngineHttpProxy:
    """Single internal HTTP/JSON bridge forwarding requests to C++ `nexus_server`."""

    def __init__(self, engine_url: str, *, timeout: float = 15.0) -> None:
        self._base_url = engine_url.rstrip("/")
        self._timeout = timeout

    def forward(
        self,
        method: str,
        path: str,
        *,
        headers: dict[str, str],
        body: bytes | None = None,
    ) -> tuple[int, bytes, str]:
        """Forward an HTTP request to `nexus_server`, preserving auth headers and status."""
        url = f"{self._base_url}{path}"
        fwd_headers: dict[str, str] = {"User-Agent": "NexusDB-Gateway/1.0"}
        for k in ("authorization", "x-api-key", "content-type"):
            for hk, hv in headers.items():
                if hk.lower() == k:
                    fwd_headers[k] = hv
        if body is not None and "content-type" not in fwd_headers:
            fwd_headers["content-type"] = "application/json"

        req = urllib.request.Request(url, data=body, method=method, headers=fwd_headers)
        try:
            with urllib.request.urlopen(req, timeout=self._timeout) as resp:  # noqa: S310
                return (
                    resp.status,
                    resp.read(),
                    resp.headers.get("Content-Type", "application/json; charset=utf-8"),
                )
        except urllib.error.HTTPError as exc:
            return (
                exc.code,
                exc.read(),
                exc.headers.get("Content-Type", "application/json; charset=utf-8"),
            )
        except Exception:
            return (
                503,
                _safe_error_json("ENGINE_UNAVAILABLE", "Engine backend is unreachable"),
                "application/json; charset=utf-8",
            )

    def json_call(
        self,
        method: str,
        path: str,
        *,
        headers: dict[str, str],
        payload: dict[str, Any] | None = None,
    ) -> tuple[int, dict[str, Any]]:
        """Execute JSON call against `nexus_server` and decode JSON body."""
        raw = json.dumps(payload).encode("utf-8") if payload is not None else None
        status, resp_bytes, _ = self.forward(method, path, headers=headers, body=raw)
        try:
            parsed = json.loads(resp_bytes.decode("utf-8")) if resp_bytes else {}
        except Exception:
            parsed = {"error": {"code": "INVALID_UPSTREAM", "message": "Malformed upstream JSON"}}
        return status, parsed


class NexusApiGateway:
    """Thread-safe HTTP gateway serving `/v1/...` routes backed by `nexus_server`."""

    def __init__(
        self,
        *,
        engine_url: str,
        jobs_dir: str | Path,
        semantic_dir: str | Path | None = None,
        dashboard_dir: str | Path | None = None,
        host: str = "127.0.0.1",
        port: int = 8000,
        max_request_bytes: int = 4 * 1024 * 1024,
        cors_origin: str = "",
        ai_provider: LLMProvider | None = None,
        embedding_provider: EmbeddingProvider | None = None,
    ) -> None:
        self._proxy = EngineHttpProxy(engine_url)
        self._jobs_dir = Path(jobs_dir)
        self._jobs_dir.mkdir(parents=True, exist_ok=True)
        resolved_sem = (
            Path(semantic_dir) if semantic_dir is not None else (self._jobs_dir / "_semantic")
        )
        self._semantic_service = SemanticSearchService(SemanticIndexStore(resolved_sem))
        if dashboard_dir is not None:
            self._dashboard_dir: Path | None = Path(dashboard_dir)
        else:
            default_dash = Path(__file__).resolve().parents[3] / "dashboard" / "dist"
            self._dashboard_dir = default_dash if default_dash.is_dir() else None
        self._host = host
        self._port = port
        self._max_request_bytes = max_request_bytes
        self._cors_origin = cors_origin
        self._ai_provider = ai_provider if ai_provider is not None else GroqProvider()
        self._embedding_provider = (
            embedding_provider if embedding_provider is not None else LocalHashEmbeddingProvider()
        )
        self._lock = threading.Lock()
        self._query_history: dict[tuple[str, str], deque[dict[str, Any]]] = {}
        self._httpd: ThreadingHTTPServer | None = None
        self._thread: threading.Thread | None = None

    @property
    def bound_port(self) -> int:
        """Return actual TCP port bound by the gateway server."""
        if self._httpd is not None:
            return int(self._httpd.server_address[1])
        return self._port

    def start(self) -> None:
        """Start listening HTTP server in a daemon thread."""
        if self._httpd is not None:
            return
        gateway = self

        class GatewayHandler(BaseHTTPRequestHandler):
            protocol_version = "HTTP/1.1"

            def log_message(self, format: str, *args: object) -> None:  # noqa: A002
                return

            def _send(
                self,
                status: int,
                body: bytes,
                content_type: str = "application/json; charset=utf-8",
            ) -> None:
                self.send_response(status)
                self.send_header("Connection", "close")
                self.send_header("Content-Length", str(len(body)))
                self.send_header("Content-Type", content_type)
                self.send_header("X-Content-Type-Options", "nosniff")
                self.send_header("Cache-Control", "no-store")
                if gateway._cors_origin:
                    self.send_header("Access-Control-Allow-Origin", gateway._cors_origin)
                    self.send_header(
                        "Access-Control-Allow-Headers",
                        "Content-Type, Authorization, X-API-Key",
                    )
                    self.send_header(
                        "Access-Control-Allow-Methods",
                        "GET, POST, PUT, PATCH, DELETE, OPTIONS",
                    )
                self.end_headers()
                if body:
                    self.wfile.write(body)

            def _read_body(self) -> tuple[bool, bytes]:
                raw_len = self.headers.get("Content-Length", "0")
                try:
                    length = int(raw_len)
                except ValueError:
                    self._send(400, _safe_error_json("INVALID_REQUEST", "Invalid Content-Length"))
                    return False, b""
                if length < 0 or length > gateway._max_request_bytes:
                    self._send(
                        413,
                        _safe_error_json(
                            "PAYLOAD_TOO_LARGE",
                            "Request body exceeds maximum allowed size",
                        ),
                    )
                    return False, b""
                data = self.rfile.read(length) if length > 0 else b""
                return True, data

            def _dispatch(self, method: str) -> None:
                ok_body, body = self._read_body()
                if not ok_body:
                    return
                headers = {k: v for k, v in self.headers.items()}
                status, resp_bytes, ctype = gateway._handle_request(
                    method, self.path, headers, body
                )
                self._send(status, resp_bytes, ctype)

            def do_OPTIONS(self) -> None:  # noqa: N802
                if gateway._cors_origin:
                    self._send(204, b"")
                else:
                    self._dispatch("OPTIONS")

            def do_GET(self) -> None:  # noqa: N802
                self._dispatch("GET")

            def do_POST(self) -> None:  # noqa: N802
                self._dispatch("POST")

            def do_PUT(self) -> None:  # noqa: N802
                self._dispatch("PUT")

            def do_PATCH(self) -> None:  # noqa: N802
                self._dispatch("PATCH")

            def do_DELETE(self) -> None:  # noqa: N802
                self._dispatch("DELETE")

        self._httpd = ThreadingHTTPServer((self._host, self._port), GatewayHandler)
        self._thread = threading.Thread(target=self._httpd.serve_forever, daemon=True)
        self._thread.start()

    def stop(self) -> None:
        """Stop the gateway server cleanly."""
        if self._httpd is not None:
            self._httpd.shutdown()
            self._httpd.server_close()
            self._httpd = None
        if self._thread is not None:
            self._thread.join(timeout=5)
            self._thread = None

    def _save_job(self, job: IngestionJob) -> None:
        with self._lock:
            tmp = self._jobs_dir / f"{job.job_id}.json.tmp"
            final = self._jobs_dir / f"{job.job_id}.json"
            tmp.write_text(json.dumps(job.to_dict(), indent=2), encoding="utf-8")
            os.replace(tmp, final)

    def _load_job(self, job_id: str) -> IngestionJob | None:
        safe_id = Path(job_id).name
        if safe_id != job_id:
            return None
        path = self._jobs_dir / f"{safe_id}.json"
        if not path.is_file():
            return None
        return IngestionJob.from_dict(json.loads(path.read_text(encoding="utf-8")))

    def _require_auth(self, headers: dict[str, str]) -> tuple[bool, int, bytes]:
        """Verify caller credentials against `nexus_server` before intelligence actions."""
        status, body, _ = self._proxy.forward("GET", "/v1/databases", headers=headers)
        if status in (401, 403, 429, 503):
            return False, status, body
        return True, 200, b""

    def _handle_request(
        self,
        method: str,
        raw_path: str,
        headers: dict[str, str],
        body: bytes,
    ) -> tuple[int, bytes, str]:
        path = raw_path.split("?", 1)[0]

        if path == "/v1/health" and method == "GET":
            st, up_json = self._proxy.json_call("GET", "/v1/health", headers={})
            return (
                200 if st == 200 else 503,
                json.dumps({"status": "ok" if st == 200 else "degraded", "engine": up_json}).encode(
                    "utf-8"
                ),
                "application/json; charset=utf-8",
            )

        if path == "/v1/openapi.json" and method == "GET":
            st, spec = self._proxy.json_call("GET", "/v1/openapi.json", headers={})
            if st != 200:
                spec = {"openapi": "3.0.3", "info": {"title": "NexusDB API"}, "paths": {}}
            paths = spec.setdefault("paths", {})
            paths["/v1/auth/me"] = {"get": {"summary": "Inspect authenticated principal role"}}
            paths["/v1/databases/{db}/metrics"] = {
                "get": {"summary": "Get real storage, WAL, and recovery metrics"}
            }
            paths["/v1/databases/{db}/backup"] = {
                "post": {"summary": "Create verified consistent backup snapshot (admin)"}
            }
            paths["/v1/ingestion/preview"] = {
                "post": {"summary": "Dry-run normalize and validate candidate ingestion rows"}
            }
            paths["/v1/ingestion/jobs"] = {
                "get": {"summary": "List ingestion jobs"},
                "post": {"summary": "Run audited streaming/batch ingestion job"},
            }
            paths["/v1/ingestion/jobs/{job_id}"] = {
                "get": {"summary": "Get persisted ingestion job status"},
            }
            paths["/v1/ai/query"] = {"post": {"summary": "Execute validated NL AI query"}}
            paths["/v1/ai/schema"] = {"post": {"summary": "AI drift & schema mapping analysis"}}
            paths["/v1/semantic/status"] = {
                "get": {"summary": "Get collection semantic index stats"}
            }
            paths["/v1/semantic/index"] = {"post": {"summary": "Build or sync semantic index"}}
            paths["/v1/semantic/reindex"] = {
                "post": {"summary": "Rebuild semantic vectors under new model/version"}
            }
            paths["/v1/semantic/search"] = {"post": {"summary": "Hybrid semantic retrieval"}}
            paths["/v1/recommendations/indexes"] = {
                "post": {"summary": "Recommendation-only index advisor"}
            }
            paths["/v1/agent/run"] = {
                "post": {"summary": "Run bounded controlled agent workflow with approval gates"}
            }
            return (
                200,
                json.dumps(spec, indent=2).encode("utf-8"),
                "application/json; charset=utf-8",
            )

        if path == "/v1/auth/me" and method == "GET":
            return self._proxy.forward(method, raw_path, headers=headers)

        if path.startswith("/v1/databases"):
            if method == "POST" and path.endswith("/query") and body:
                self._record_query_signal(path, body)
            return self._proxy.forward(method, raw_path, headers=headers, body=body or None)

        if path == "/v1/ingestion/preview" and method == "POST":
            return self._handle_ingestion_preview(headers, body)

        if path == "/v1/ingestion/jobs" and method == "GET":
            ok, st, err_b = self._require_auth(headers)
            if not ok:
                return st, err_b, "application/json; charset=utf-8"
            jobs = [
                IngestionJob.from_dict(json.loads(p.read_text(encoding="utf-8"))).to_dict()
                for p in sorted(self._jobs_dir.glob("*.json"))
            ]
            return (
                200,
                json.dumps({"jobs": jobs}).encode("utf-8"),
                "application/json; charset=utf-8",
            )

        if path.startswith("/v1/ingestion/jobs/") and method == "GET":
            ok, st, err_b = self._require_auth(headers)
            if not ok:
                return st, err_b, "application/json; charset=utf-8"
            job_id = urllib.parse.unquote(path[len("/v1/ingestion/jobs/") :])
            job = self._load_job(job_id)
            if job is None:
                return (
                    404,
                    _safe_error_json("JOB_NOT_FOUND", "Ingestion job not found"),
                    "application/json; charset=utf-8",
                )
            data = job.to_dict()
            data["report_reference"] = (
                Path(job.report_reference).name if job.report_reference else None
            )
            return 200, json.dumps(data).encode("utf-8"), "application/json; charset=utf-8"

        if path == "/v1/ingestion/jobs" and method == "POST":
            return self._handle_ingestion_post(headers, body)

        if path == "/v1/ai/query" and method == "POST":
            return self._handle_ai_query(headers, body)

        if path == "/v1/ai/schema" and method == "POST":
            return self._handle_ai_schema(headers, body)

        if path == "/v1/semantic/status" and method == "GET":
            return self._handle_semantic_status(headers, raw_path)

        if path == "/v1/semantic/index" and method == "POST":
            return self._handle_semantic_index(headers, body, reindex=False)

        if path == "/v1/semantic/reindex" and method == "POST":
            return self._handle_semantic_index(headers, body, reindex=True)

        if path == "/v1/semantic/search" and method == "POST":
            return self._handle_semantic_search(headers, body)

        if path == "/v1/recommendations/indexes" and method == "POST":
            return self._handle_recommendations(headers, body)

        if path == "/v1/agent/run" and method == "POST":
            return self._handle_agent_run(headers, body)

        if method == "GET" and not path.startswith("/v1/") and self._dashboard_dir is not None:
            served = self._serve_dashboard_static(path)
            if served is not None:
                return served

        return (
            404,
            _safe_error_json("ROUTE_NOT_FOUND", "Unknown API endpoint"),
            "application/json; charset=utf-8",
        )

    def _handle_ingestion_post(
        self, headers: dict[str, str], body: bytes
    ) -> tuple[int, bytes, str]:
        try:
            payload = json.loads(body.decode("utf-8"))
        except Exception:
            return (
                400,
                _safe_error_json("INVALID_REQUEST", "Request body must be valid JSON"),
                "application/json; charset=utf-8",
            )
        if not isinstance(payload, dict):
            return (
                400,
                _safe_error_json("INVALID_REQUEST", "Request body must be a JSON object"),
                "application/json; charset=utf-8",
            )

        db_name = str(payload.get("database", ""))
        col_name = str(payload.get("collection", ""))
        if not db_name or not col_name:
            return (
                400,
                _safe_error_json("INVALID_ARGUMENT", "Missing 'database' or 'collection'"),
                "application/json; charset=utf-8",
            )

        batch_size = int(payload.get("batch_size", 500))
        if batch_size <= 0:
            return (
                400,
                _safe_error_json("INVALID_ARGUMENT", "'batch_size' must be positive"),
                "application/json; charset=utf-8",
            )

        idem_str = str(payload.get("idempotency", "skip"))
        try:
            idem_policy = IdempotencyPolicy(idem_str)
        except ValueError:
            return (
                400,
                _safe_error_json("INVALID_ARGUMENT", "Invalid idempotency policy"),
                "application/json; charset=utf-8",
            )
        idem_key = payload.get("idempotency_key")
        source_path = payload.get("source_path")
        inline_docs = payload.get("documents")
        inline_content = payload.get("content")
        inline_fmt = str(payload.get("format", payload.get("source_type", "jsonl"))).lower()

        if source_path is None and inline_docs is None and inline_content is None:
            return (
                400,
                _safe_error_json(
                    "INVALID_ARGUMENT",
                    "Provide 'source_path', 'documents', or 'content'",
                ),
                "application/json; charset=utf-8",
            )

        # Verify caller authorization against engine collection first.
        st_col, col_check = self._proxy.json_call(
            "GET",
            f"/v1/databases/{_quote(db_name)}/collections/{_quote(col_name)}/schema",
            headers=headers,
        )
        if st_col != 200:
            return st_col, json.dumps(col_check).encode("utf-8"), "application/json; charset=utf-8"

        job_id = str(payload.get("job_id") or f"job_{uuid.uuid4().hex[:12]}")
        rej_path = self._jobs_dir / f"{Path(job_id).name}_rejections.jsonl"
        if rej_path.exists():
            rej_path.unlink()

        src_type = SourceType.JSONL
        src_name = "inline_documents"
        if source_path is not None:
            fmt = payload.get("source_type")
            adapter = create_file_adapter(source_path, source_type=SourceType(fmt) if fmt else None)
            src_type = adapter.source_type
            src_name = Path(str(source_path)).name
            records_iter = adapter.stream()
            coerce = adapter.default_coerce_strings
        elif inline_content is not None:
            src_type, records_iter, coerce = self._iter_inline_content(
                str(inline_content), inline_fmt
            )
            src_name = f"inline_{inline_fmt}"
        else:
            if not isinstance(inline_docs, list):
                return (
                    400,
                    _safe_error_json("INVALID_ARGUMENT", "'documents' must be an array"),
                    "application/json; charset=utf-8",
                )
            coerce = False
            records_iter = (
                SourceRecord(row_number=idx + 1, document=d)
                if isinstance(d, dict)
                else SourceRecord(row_number=idx + 1, parse_error="Element must be JSON object")
                for idx, d in enumerate(inline_docs)
            )

        job = IngestionJob(
            job_id=job_id,
            collection=col_name,
            source_type=src_type,
            source_name=src_name,
            status=IngestionStatus.RUNNING,
            batch_size=batch_size,
            started_at=_utc_now_iso(),
            idempotency_policy=idem_policy,
            idempotency_key=idem_key,
            report_reference=rej_path.name,
        )
        self._save_job(job)

        batch_docs: list[dict[str, Any]] = []
        batch_rows: list[int] = []
        batch_url = (
            f"/v1/databases/{_quote(db_name)}/collections/{_quote(col_name)}/documents/batch"
        )

        with rej_path.open("a", encoding="utf-8") as rej_fh:

            def flush_batch() -> tuple[int, dict[str, Any]] | None:
                if not batch_docs:
                    return None
                st, rep = self._proxy.json_call(
                    "POST",
                    batch_url,
                    headers=headers,
                    payload={"documents": batch_docs, "idempotency": idem_policy.value},
                )
                if st != 200:
                    return st, rep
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
                    )
                    rej_fh.write(json.dumps(rej.to_dict()) + "\n")
                batch_docs.clear()
                batch_rows.clear()
                self._save_job(job)
                return None

            for rec in records_iter:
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
                    rej_fh.write(json.dumps(rej.to_dict()) + "\n")
                    continue
                norm = normalize_document(
                    rec.document,
                    coerce_strings=coerce,
                    idempotency_key=idem_key,
                    row_number=rec.row_number,
                )
                batch_docs.append(norm)
                batch_rows.append(rec.row_number)
                if len(batch_docs) >= batch_size:
                    err_resp = flush_batch()
                    if err_resp is not None:
                        st, rep = err_resp
                        job.status = IngestionStatus.FAILED
                        job.error_summary = "Engine batch failed"
                        job.ended_at = _utc_now_iso()
                        self._save_job(job)
                        return (
                            st,
                            json.dumps(rep).encode("utf-8"),
                            "application/json; charset=utf-8",
                        )

            err_resp = flush_batch()
            if err_resp is not None:
                st, rep = err_resp
                job.status = IngestionStatus.FAILED
                job.error_summary = "Engine batch failed"
                job.ended_at = _utc_now_iso()
                self._save_job(job)
                return st, json.dumps(rep).encode("utf-8"), "application/json; charset=utf-8"

        job.status = IngestionStatus.COMPLETED
        job.ended_at = _utc_now_iso()
        if job.rejected_count > 0:
            job.error_summary = f"Completed with {job.rejected_count} rejected record(s)"
        self._save_job(job)
        return (
            200,
            json.dumps(job.to_dict()).encode("utf-8"),
            "application/json; charset=utf-8",
        )

    def _handle_ai_query(self, headers: dict[str, str], body: bytes) -> tuple[int, bytes, str]:
        try:
            payload = json.loads(body.decode("utf-8"))
        except Exception:
            return (
                400,
                _safe_error_json("INVALID_REQUEST", "Request body must be valid JSON"),
                "application/json; charset=utf-8",
            )
        db_name = str(payload.get("database", ""))
        question = str(payload.get("question", "")).strip()
        if not db_name or not question:
            return (
                400,
                _safe_error_json("INVALID_ARGUMENT", "Missing 'database' or 'question'"),
                "application/json; charset=utf-8",
            )

        # Fetch authorized collections & schemas from C++ nexus_server using caller credentials!
        st_cols, cols_resp = self._proxy.json_call(
            "GET", f"/v1/databases/{_quote(db_name)}/collections", headers=headers
        )
        if st_cols != 200:
            return st_cols, json.dumps(cols_resp).encode("utf-8"), "application/json; charset=utf-8"

        visible_cols = list(cols_resp.get("collections", []))
        allowed_req = payload.get("allowed_collections")
        allowed_set = (
            frozenset(str(c) for c in allowed_req) if isinstance(allowed_req, list) else None
        )
        perms = UserPermissions(allowed_collections=allowed_set, allow_writes=False)
        max_limit = min(int(payload.get("max_limit", 50)), 100)
        limits = QuerySafetyLimits(max_limit=max_limit)

        collections_ctx: dict[str, Any] = {}
        for col in visible_cols:
            if allowed_set is not None and col not in allowed_set:
                continue
            st_sch, sch_resp = self._proxy.json_call(
                "GET",
                f"/v1/databases/{_quote(db_name)}/collections/{_quote(col)}/schema",
                headers=headers,
            )
            if st_sch != 200:
                continue
            observed = sch_resp.get("observed", {})
            enforced = sch_resp.get("enforced", {})
            fields_ctx: dict[str, Any] = {}
            for path, f_obs in observed.get("fields", {}).items():
                if any(red in path.lower() for red in perms.redacted_fields):
                    fields_ctx[path] = {"types": f_obs.get("types", {}), "redacted": True}
                else:
                    fields_ctx[path] = {
                        "types": f_obs.get("types", {}),
                        "mixed_type": f_obs.get("mixed_type", False),
                        "null_count": f_obs.get("null_count", 0),
                    }
            collections_ctx[col] = {
                "document_count": observed.get("document_count", 0),
                "schema_version": observed.get("schema_version", 0),
                "fields": fields_ctx,
                "enforced_mode": enforced.get("mode", "off"),
            }

        context = {
            "prompt_version": PROMPT_VERSION,
            "external_provider_disclosure": (
                "Context contains schema metadata only (never full collection contents)."
            ),
            "collections": collections_ctx,
        }
        base_prompt = SchemaContextBuilder.format_query_prompt(context, question)
        current_prompt = base_prompt

        usage = AiUsageMetrics(
            provider_name=self._ai_provider.provider_name,
            model_name=self._ai_provider.model_name,
            prompt_version=PROMPT_VERSION,
        )
        validation_errors: list[str] = []
        proposal: StructuredQueryProposal | None = None
        t0 = time.perf_counter()

        try:
            for attempt in range(limits.max_repair_attempts + 1):
                resp = self._ai_provider.generate_structured(
                    SYSTEM_QUERY_POLICY, current_prompt, timeout_seconds=limits.timeout_seconds
                )
                usage.prompt_tokens += resp.prompt_tokens
                usage.completion_tokens += resp.completion_tokens
                usage.model_name = resp.model_name
                try:
                    proposal = QueryProposalValidator.validate_raw_json(
                        resp.raw_text,
                        known_collections=set(visible_cols),
                        permissions=perms,
                        limits=limits,
                        write_confirmed=False,
                    )
                    usage.repair_attempts = attempt
                    break
                except ProposalValidationError as exc:
                    validation_errors.append(str(exc))
                    if attempt >= limits.max_repair_attempts:
                        return (
                            400,
                            _safe_error_json("AI_VALIDATION_FAILED", str(exc)),
                            "application/json; charset=utf-8",
                        )
                    current_prompt = (
                        f"{base_prompt}\n\nPREVIOUS_VALIDATION_ERROR: {exc}\n"
                        "Repair your JSON response strictly following the allowed schema."
                    )
        except ProviderError as exc:
            return (
                503,
                _safe_error_json("AI_PROVIDER_ERROR", str(exc)),
                "application/json; charset=utf-8",
            )

        assert proposal is not None
        st_q, q_resp = self._proxy.json_call(
            "POST",
            f"/v1/databases/{_quote(db_name)}/collections/{_quote(proposal.collection)}/query",
            headers=headers,
            payload=proposal.to_engine_query(),
        )
        if st_q != 200:
            return st_q, json.dumps(q_resp).encode("utf-8"), "application/json; charset=utf-8"

        docs = list(q_resp.get("documents", []))
        explain = dict(q_resp.get("explain", {}))
        telemetry = {
            "returned": len(docs),
            "strategy": explain.get("strategy", "unknown"),
            "documents_examined": explain.get("documents_examined", 0),
            "page_reads": explain.get("page_reads", 0),
            "elapsed_us": explain.get("elapsed_us", 0),
        }
        usage.latency_ms = (time.perf_counter() - t0) * 1000.0
        result = AiQueryResult(
            question=question,
            proposal=proposal,
            validation_errors=validation_errors,
            documents=docs,
            engine_telemetry=telemetry,
            explanation=_summarize_with_real_telemetry(proposal, docs, telemetry),
            usage=usage,
        )
        return (
            200,
            json.dumps(result.to_dict()).encode("utf-8"),
            "application/json; charset=utf-8",
        )

    def _handle_ai_schema(self, headers: dict[str, str], body: bytes) -> tuple[int, bytes, str]:
        try:
            payload = json.loads(body.decode("utf-8"))
        except Exception:
            return (
                400,
                _safe_error_json("INVALID_REQUEST", "Request body must be valid JSON"),
                "application/json; charset=utf-8",
            )
        db_name = str(payload.get("database", ""))
        col_name = str(payload.get("collection", ""))
        offline = bool(payload.get("offline", False))
        if not db_name or not col_name:
            return (
                400,
                _safe_error_json("INVALID_ARGUMENT", "Missing 'database' or 'collection'"),
                "application/json; charset=utf-8",
            )

        st_s, sch = self._proxy.json_call(
            "GET",
            f"/v1/databases/{_quote(db_name)}/collections/{_quote(col_name)}/schema",
            headers=headers,
        )
        if st_s != 200:
            return st_s, json.dumps(sch).encode("utf-8"), "application/json; charset=utf-8"

        st_d, drift_resp = self._proxy.json_call(
            "GET",
            f"/v1/databases/{_quote(db_name)}/collections/{_quote(col_name)}/schema/drift",
            headers=headers,
        )
        drift_events = list(drift_resp.get("drift_events", [])) if st_d == 200 else []

        observed = sch.get("observed", {})
        fields = observed.get("fields", {})
        total_docs = int(observed.get("document_count", 0))
        drift_explanations = [
            {
                "schema_version": ev.get("schema_version", 0),
                "category": ev.get("category", ""),
                "field_path": ev.get("field_path", ""),
                "explanation": ev.get("details", ""),
                "evidence_ref": f"drift_events[v={ev.get('schema_version', 0)}]",
            }
            for ev in drift_events
        ]
        suspicious = []
        for path, info in fields.items():
            if info.get("mixed_type"):
                suspicious.append(
                    {
                        "field_path": path,
                        "issue": "mixed_types",
                        "summary": f"Field '{path}' observed multiple incompatible value types",
                    }
                )
            if total_docs > 0 and info.get("null_count", 0) > 0:
                suspicious.append(
                    {
                        "field_path": path,
                        "issue": "explicit_nulls",
                        "summary": f"Field '{path}' contains {info['null_count']} explicit null(s)",
                    }
                )

        mapping_proposals: list[SchemaMappingProposal] = []
        usage = AiUsageMetrics(
            provider_name="none" if offline else self._ai_provider.provider_name,
            model_name="offline" if offline else self._ai_provider.model_name,
            prompt_version=PROMPT_VERSION,
        )
        if not offline:
            snapshot = {
                "collection": col_name,
                "document_count": total_docs,
                "fields": fields,
                "enforced": sch.get("enforced", {}),
                "drift_events": drift_events[-20:],
            }
            try:
                resp = self._ai_provider.generate_structured(
                    SYSTEM_SCHEMA_POLICY,
                    f"<SCHEMA_CONTEXT>\n{json.dumps(snapshot, indent=2)}\n</SCHEMA_CONTEXT>",
                )
                usage.prompt_tokens = resp.prompt_tokens
                usage.completion_tokens = resp.completion_tokens
                usage.latency_ms = resp.latency_ms
                parsed = json.loads(resp.raw_text)
                for item in parsed.get("mapping_proposals", []):
                    if (
                        isinstance(item, dict)
                        and item.get("source_field")
                        and item.get("target_field")
                    ):
                        mapping_proposals.append(
                            SchemaMappingProposal(
                                source_field=str(item["source_field"]),
                                target_field=str(item["target_field"]),
                                confidence=float(item.get("confidence", 0.5)),
                                reasoning=str(item.get("reasoning", "")),
                                evidence_refs=[str(r) for r in item.get("evidence_refs", [])],
                                requires_approval=True,
                            )
                        )
            except Exception as exc:
                usage.status = "mapping_warning"
                usage.error_summary = str(exc)

        rep = SchemaIntelligenceReport(
            collection=col_name,
            drift_explanations=drift_explanations,
            suspicious_patterns=suspicious,
            mapping_proposals=mapping_proposals,
            usage=usage,
        )
        return (
            200,
            json.dumps(rep.to_dict()).encode("utf-8"),
            "application/json; charset=utf-8",
        )

    def _record_query_signal(self, path: str, body: bytes) -> None:
        parts = [urllib.parse.unquote(p) for p in path.strip("/").split("/")]
        if len(parts) != 6 or parts[0] != "v1" or parts[1] != "databases" or parts[5] != "query":
            return
        try:
            q = json.loads(body.decode("utf-8"))
        except Exception:
            return
        if not isinstance(q, dict) or str(q.get("operation", "find")) != "find":
            return
        key = (parts[2], parts[4])
        with self._lock:
            buf = self._query_history.setdefault(key, deque(maxlen=200))
            buf.append({"filter": q.get("filter", {}), "sort": q.get("sort")})

    @staticmethod
    def _iter_inline_content(content: str, fmt: str) -> tuple[SourceType, Any, bool]:
        if fmt == "csv":

            def csv_gen() -> Any:
                reader = csv.DictReader(io.StringIO(content))
                for idx, row in enumerate(reader, start=1):
                    clean = {str(k): v for k, v in row.items() if k is not None}
                    yield SourceRecord(row_number=idx, document=clean)

            return SourceType.CSV, csv_gen(), True

        if fmt in ("json", "json_array"):

            def json_arr_gen() -> Any:
                try:
                    arr = json.loads(content)
                except Exception as exc:
                    yield SourceRecord(row_number=1, parse_error=f"Invalid JSON: {exc}")
                    return
                if not isinstance(arr, list):
                    yield SourceRecord(row_number=1, parse_error="Expected JSON array")
                    return
                for idx, item in enumerate(arr, start=1):
                    if isinstance(item, dict):
                        yield SourceRecord(row_number=idx, document=item)
                    else:
                        yield SourceRecord(
                            row_number=idx, parse_error="Array item must be a JSON object"
                        )

            return SourceType.JSON_ARRAY, json_arr_gen(), False

        def jsonl_gen() -> Any:
            for idx, line in enumerate(content.splitlines(), start=1):
                raw = line.strip()
                if not raw:
                    continue
                try:
                    obj = json.loads(raw)
                except Exception as exc:
                    yield SourceRecord(row_number=idx, parse_error=f"Malformed JSON: {exc}")
                    continue
                if isinstance(obj, dict):
                    yield SourceRecord(row_number=idx, document=obj)
                else:
                    yield SourceRecord(row_number=idx, parse_error="Line must be a JSON object")

        return SourceType.JSONL, jsonl_gen(), False

    @staticmethod
    def _parse_json_obj(body: bytes) -> tuple[dict[str, Any] | None, tuple[int, bytes, str] | None]:
        try:
            payload = json.loads(body.decode("utf-8"))
        except Exception:
            return None, (
                400,
                _safe_error_json("INVALID_REQUEST", "Request body must be valid JSON"),
                "application/json; charset=utf-8",
            )
        if not isinstance(payload, dict):
            return None, (
                400,
                _safe_error_json("INVALID_REQUEST", "Request body must be a JSON object"),
                "application/json; charset=utf-8",
            )
        return payload, None

    def _resolve_embedding_provider(self, payload: dict[str, Any]) -> EmbeddingProvider:
        if (
            "provider" not in payload
            and "model_id" not in payload
            and "model_version" not in payload
            and "dimension" not in payload
            and "base_url" not in payload
        ):
            return self._embedding_provider
        return build_embedding_provider(
            str(payload.get("provider", self._embedding_provider.provider_name)),
            model_id=payload.get("model_id") or self._embedding_provider.model_id,
            model_version=str(payload.get("model_version", self._embedding_provider.model_version)),
            dimension=int(payload.get("dimension", self._embedding_provider.dimension)),
            base_url=payload.get("base_url"),
        )

    def _handle_ingestion_preview(
        self, headers: dict[str, str], body: bytes
    ) -> tuple[int, bytes, str]:
        payload, err = self._parse_json_obj(body)
        if err is not None or payload is None:
            return err or (400, b"", "application/json; charset=utf-8")

        db_name = str(payload.get("database", ""))
        col_name = str(payload.get("collection", ""))
        if not db_name or not col_name:
            return (
                400,
                _safe_error_json("INVALID_ARGUMENT", "Missing 'database' or 'collection'"),
                "application/json; charset=utf-8",
            )

        st_s, sch = self._proxy.json_call(
            "GET",
            f"/v1/databases/{_quote(db_name)}/collections/{_quote(col_name)}/schema",
            headers=headers,
        )
        if st_s != 200:
            return st_s, json.dumps(sch).encode("utf-8"), "application/json; charset=utf-8"

        limit = min(max(int(payload.get("limit", 25)), 1), 100)
        docs_in = payload.get("documents")
        content = payload.get("content")
        fmt = str(payload.get("format", "jsonl")).lower()

        if docs_in is not None:
            if not isinstance(docs_in, list):
                return (
                    400,
                    _safe_error_json("INVALID_ARGUMENT", "'documents' must be an array"),
                    "application/json; charset=utf-8",
                )
            coerce = False
            records = [
                SourceRecord(row_number=i + 1, document=d)
                if isinstance(d, dict)
                else SourceRecord(row_number=i + 1, parse_error="Element must be a JSON object")
                for i, d in enumerate(docs_in[:limit])
            ]
        elif content is not None:
            _, gen, coerce = self._iter_inline_content(str(content), fmt)
            records = []
            for rec in gen:
                records.append(rec)
                if len(records) >= limit:
                    break
        else:
            return (
                400,
                _safe_error_json("INVALID_ARGUMENT", "Provide 'content' or 'documents'"),
                "application/json; charset=utf-8",
            )

        enforced = sch.get("enforced", {})
        req_fields = list(enforced.get("required_fields", []))
        sample_normalized: list[dict[str, Any]] = []
        errors: list[dict[str, Any]] = []
        inferred_fields: dict[str, set[str]] = {}

        for rec in records:
            if rec.parse_error or rec.document is None:
                errors.append({"row": rec.row_number, "error": rec.parse_error or "Empty record"})
                continue
            norm = normalize_document(rec.document, coerce_strings=coerce)
            missing = [f for f in req_fields if f not in norm or norm[f] is None]
            if missing:
                errors.append(
                    {
                        "row": rec.row_number,
                        "error": f"Missing required field(s): {', '.join(missing)}",
                    }
                )
                continue
            for k, v in norm.items():
                inferred_fields.setdefault(k, set()).add(type(v).__name__)
            if len(sample_normalized) < 10:
                sample_normalized.append(norm)

        out = {
            "database": db_name,
            "collection": col_name,
            "preview_count": len(records),
            "valid_count": len(records) - len(errors),
            "error_count": len(errors),
            "inferred_types": {k: sorted(v) for k, v in sorted(inferred_fields.items())},
            "sample_documents": sample_normalized,
            "errors": errors[:25],
            "enforced_mode": enforced.get("mode", "off"),
        }
        return 200, json.dumps(out).encode("utf-8"), "application/json; charset=utf-8"

    def _handle_semantic_status(
        self, headers: dict[str, str], raw_path: str
    ) -> tuple[int, bytes, str]:
        ok, st, err_b = self._require_auth(headers)
        if not ok:
            return st, err_b, "application/json; charset=utf-8"
        qs = urllib.parse.parse_qs(urllib.parse.urlsplit(raw_path).query)
        db_name = str(qs.get("database", [""])[0])
        col_name = str(qs.get("collection", [""])[0])
        if not db_name or not col_name:
            return (
                400,
                _safe_error_json(
                    "INVALID_ARGUMENT", "Query params 'database' and 'collection' required"
                ),
                "application/json; charset=utf-8",
            )
        st_s, sch = self._proxy.json_call(
            "GET",
            f"/v1/databases/{_quote(db_name)}/collections/{_quote(col_name)}/schema",
            headers=headers,
        )
        if st_s != 200:
            return st_s, json.dumps(sch).encode("utf-8"), "application/json; charset=utf-8"
        stats = self._semantic_service.stats(db_name, col_name)
        return 200, json.dumps(stats.to_dict()).encode("utf-8"), "application/json; charset=utf-8"

    def _handle_semantic_index(
        self, headers: dict[str, str], body: bytes, *, reindex: bool
    ) -> tuple[int, bytes, str]:
        payload, err = self._parse_json_obj(body)
        if err is not None or payload is None:
            return err or (400, b"", "application/json; charset=utf-8")

        db_name = str(payload.get("database", ""))
        col_name = str(payload.get("collection", ""))
        if not db_name or not col_name:
            return (
                400,
                _safe_error_json("INVALID_ARGUMENT", "Missing 'database' or 'collection'"),
                "application/json; charset=utf-8",
            )

        st_me, me = self._proxy.json_call("GET", "/v1/auth/me", headers=headers)
        if st_me != 200:
            return st_me, json.dumps(me).encode("utf-8"), "application/json; charset=utf-8"
        if str(me.get("role", "reader")) == "reader":
            return (
                403,
                _safe_error_json(
                    "FORBIDDEN", "Writer or Admin role required to build semantic index"
                ),
                "application/json; charset=utf-8",
            )

        st_s, sch = self._proxy.json_call(
            "GET",
            f"/v1/databases/{_quote(db_name)}/collections/{_quote(col_name)}/schema",
            headers=headers,
        )
        if st_s != 200:
            return st_s, json.dumps(sch).encode("utf-8"), "application/json; charset=utf-8"

        raw_fields = payload.get("text_fields") or []
        text_fields = tuple(str(f) for f in raw_fields if str(f).strip())
        try:
            provider = self._resolve_embedding_provider(payload)
            adapter = GatewayStoreAdapter(self._proxy, headers)
            if reindex:
                stats = self._semantic_service.reindex(
                    adapter, db_name, col_name, provider, text_fields=text_fields
                )
            else:
                stats = self._semantic_service.index_collection(
                    adapter, db_name, col_name, provider, text_fields=text_fields
                )
            return (
                200,
                json.dumps(stats.to_dict()).encode("utf-8"),
                "application/json; charset=utf-8",
            )
        except (DimensionMismatchError, ModelVersionMismatchError) as exc:
            return (
                409,
                _safe_error_json("SEMANTIC_INDEX_CONFLICT", str(exc)),
                "application/json; charset=utf-8",
            )
        except ProviderUnavailableError as exc:
            return (
                503,
                _safe_error_json("PROVIDER_UNAVAILABLE", str(exc)),
                "application/json; charset=utf-8",
            )
        except (SemanticError, ValueError) as exc:
            return (
                400,
                _safe_error_json("SEMANTIC_ERROR", str(exc)),
                "application/json; charset=utf-8",
            )

    def _handle_semantic_search(
        self, headers: dict[str, str], body: bytes
    ) -> tuple[int, bytes, str]:
        payload, err = self._parse_json_obj(body)
        if err is not None or payload is None:
            return err or (400, b"", "application/json; charset=utf-8")

        db_name = str(payload.get("database", ""))
        col_name = str(payload.get("collection", ""))
        query_text = str(payload.get("query", "")).strip()
        if not db_name or not col_name or not query_text:
            return (
                400,
                _safe_error_json(
                    "INVALID_ARGUMENT", "Missing 'database', 'collection', or 'query'"
                ),
                "application/json; charset=utf-8",
            )

        st_s, sch = self._proxy.json_call(
            "GET",
            f"/v1/databases/{_quote(db_name)}/collections/{_quote(col_name)}/schema",
            headers=headers,
        )
        if st_s != 200:
            return st_s, json.dumps(sch).encode("utf-8"), "application/json; charset=utf-8"

        try:
            provider = self._resolve_embedding_provider(payload)
            adapter = GatewayStoreAdapter(self._proxy, headers)
            res = self._semantic_service.search(
                adapter,
                db_name,
                col_name,
                query_text,
                provider,
                top_k=int(payload.get("top_k", 5)),
                metadata_filter=payload.get("filter"),
                refresh_stale=bool(payload.get("refresh_stale", True)),
            )
            return (
                200,
                json.dumps(res.to_dict()).encode("utf-8"),
                "application/json; charset=utf-8",
            )
        except (DimensionMismatchError, ModelVersionMismatchError) as exc:
            return (
                409,
                _safe_error_json("SEMANTIC_INDEX_CONFLICT", str(exc)),
                "application/json; charset=utf-8",
            )
        except ProviderUnavailableError as exc:
            return (
                503,
                _safe_error_json("PROVIDER_UNAVAILABLE", str(exc)),
                "application/json; charset=utf-8",
            )
        except (SemanticError, ValueError) as exc:
            return (
                400,
                _safe_error_json("SEMANTIC_ERROR", str(exc)),
                "application/json; charset=utf-8",
            )

    def _handle_recommendations(
        self, headers: dict[str, str], body: bytes
    ) -> tuple[int, bytes, str]:
        payload, err = self._parse_json_obj(body)
        if err is not None or payload is None:
            return err or (400, b"", "application/json; charset=utf-8")

        db_name = str(payload.get("database", ""))
        col_name = str(payload.get("collection", ""))
        if not db_name or not col_name:
            return (
                400,
                _safe_error_json("INVALID_ARGUMENT", "Missing 'database' or 'collection'"),
                "application/json; charset=utf-8",
            )

        base = f"/v1/databases/{_quote(db_name)}/collections/{_quote(col_name)}"
        st_s, sch = self._proxy.json_call("GET", f"{base}/schema", headers=headers)
        if st_s != 200:
            return st_s, json.dumps(sch).encode("utf-8"), "application/json; charset=utf-8"
        st_i, idxs = self._proxy.json_call("GET", f"{base}/indexes", headers=headers)
        if st_i != 200:
            return st_i, json.dumps(idxs).encode("utf-8"), "application/json; charset=utf-8"

        samples: list[dict[str, Any]] = []
        with self._lock:
            samples.extend(list(self._query_history.get((db_name, col_name), ())))
        if isinstance(payload.get("sample_queries"), list):
            samples.extend(q for q in payload["sample_queries"] if isinstance(q, dict))

        recs = IndexRecommender.recommend(
            db_name,
            col_name,
            schema_info=sch,
            existing_indexes=list(idxs.get("indexes", [])),
            sample_queries=samples,
        )
        out = {
            "database": db_name,
            "collection": col_name,
            "observed_queries_analyzed": len(samples),
            "recommendations": [r.to_dict() for r in recs],
        }
        return 200, json.dumps(out).encode("utf-8"), "application/json; charset=utf-8"

    def _handle_agent_run(self, headers: dict[str, str], body: bytes) -> tuple[int, bytes, str]:
        payload, err = self._parse_json_obj(body)
        if err is not None or payload is None:
            return err or (400, b"", "application/json; charset=utf-8")

        db_name = str(payload.get("database", ""))
        goal = str(payload.get("goal", "")).strip()
        collection = payload.get("collection")
        if not db_name or not goal:
            return (
                400,
                _safe_error_json("INVALID_ARGUMENT", "Missing 'database' or 'goal'"),
                "application/json; charset=utf-8",
            )

        st_me, me = self._proxy.json_call("GET", "/v1/auth/me", headers=headers)
        if st_me != 200:
            return st_me, json.dumps(me).encode("utf-8"), "application/json; charset=utf-8"
        caller_role = str(me.get("role", "reader"))

        st_cols, cols_resp = self._proxy.json_call(
            "GET", f"/v1/databases/{_quote(db_name)}/collections", headers=headers
        )
        if st_cols != 200:
            return st_cols, json.dumps(cols_resp).encode("utf-8"), "application/json; charset=utf-8"

        allowed_tools = payload.get("allowed_tools")
        if allowed_tools is None:
            allowed_tools = list(DEFAULT_READ_ONLY_TOOLS)

        limits = AgentLimits(
            max_steps=min(max(int(payload.get("max_steps", 6)), 1), 12),
            max_seconds=min(max(float(payload.get("max_seconds", 25.0)), 1.0), 60.0),
            max_tokens=min(max(int(payload.get("max_tokens", 8000)), 256), 32000),
        )

        provider = self._ai_provider
        model_override = payload.get("model")
        if (
            isinstance(model_override, str)
            and model_override.strip()
            and isinstance(provider, GroqProvider)
        ):
            provider = GroqProvider(model_name=model_override.strip())

        orch = AgentOrchestrator(
            provider=provider,
            backend=GatewayAgentToolBackend(self._proxy, headers),
            limits=limits,
        )
        res = orch.run(
            goal=goal,
            database=db_name,
            collection=str(collection) if collection else None,
            allowed_tools=[str(t) for t in allowed_tools],
            caller_role=caller_role,
            approved_actions=payload.get("approved_actions"),
        )
        return 200, json.dumps(res.to_dict()).encode("utf-8"), "application/json; charset=utf-8"

    def _serve_dashboard_static(self, raw_path: str) -> tuple[int, bytes, str] | None:
        if self._dashboard_dir is None or not self._dashboard_dir.is_dir():
            return None
        root = self._dashboard_dir.resolve()
        rel = raw_path.lstrip("/")
        if not rel:
            rel = "index.html"
        candidate = (root / rel).resolve()
        try:
            candidate.relative_to(root)
        except ValueError:
            return None
        if not candidate.is_file():
            # SPA fallback to index.html for client navigation routes
            if "." not in Path(rel).name:
                idx = root / "index.html"
                if idx.is_file():
                    return 200, idx.read_bytes(), "text/html; charset=utf-8"
            return None
        ctype, _ = mimetypes.guess_type(str(candidate))
        if not ctype:
            ctype = "application/octet-stream"
        elif ctype.startswith("text/") or ctype == "application/javascript":
            ctype = f"{ctype}; charset=utf-8"
        return 200, candidate.read_bytes(), ctype
