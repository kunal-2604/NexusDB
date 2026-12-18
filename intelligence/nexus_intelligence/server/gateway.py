"""Unified HTTP API Gateway unifying C++ `nexus_server` with Python Ingestion & AI routes."""

from __future__ import annotations

import json
import os
import threading
import time
import urllib.error
import urllib.parse
import urllib.request
import uuid
from datetime import UTC, datetime
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer
from pathlib import Path
from typing import Any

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
    SourceType,
)
from nexus_intelligence.ingestion.normalizer import normalize_document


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
        host: str = "127.0.0.1",
        port: int = 8000,
        max_request_bytes: int = 4 * 1024 * 1024,
        cors_origin: str = "",
        ai_provider: LLMProvider | None = None,
    ) -> None:
        self._proxy = EngineHttpProxy(engine_url)
        self._jobs_dir = Path(jobs_dir)
        self._jobs_dir.mkdir(parents=True, exist_ok=True)
        self._host = host
        self._port = port
        self._max_request_bytes = max_request_bytes
        self._cors_origin = cors_origin
        self._ai_provider = ai_provider if ai_provider is not None else GroqProvider()
        self._lock = threading.Lock()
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
            paths["/v1/ingestion/jobs"] = {
                "get": {"summary": "List ingestion jobs"},
                "post": {"summary": "Run audited streaming/batch ingestion job"},
            }
            paths["/v1/ingestion/jobs/{job_id}"] = {
                "get": {"summary": "Get persisted ingestion job status"},
            }
            paths["/v1/ai/query"] = {"post": {"summary": "Execute validated NL AI query"}}
            paths["/v1/ai/schema"] = {"post": {"summary": "AI drift & schema mapping analysis"}}
            return (
                200,
                json.dumps(spec, indent=2).encode("utf-8"),
                "application/json; charset=utf-8",
            )

        if path.startswith("/v1/databases"):
            return self._proxy.forward(method, raw_path, headers=headers, body=body or None)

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

        if source_path is None and inline_docs is None:
            return (
                400,
                _safe_error_json("INVALID_ARGUMENT", "Provide either 'source_path' or 'documents'"),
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
        else:
            if not isinstance(inline_docs, list):
                return (
                    400,
                    _safe_error_json("INVALID_ARGUMENT", "'documents' must be an array"),
                    "application/json; charset=utf-8",
                )
            coerce = False
            from nexus_intelligence.ingestion.models import SourceRecord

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
