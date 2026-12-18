"""NexusDB Python SDK client talking to the versioned HTTP v1 Server API."""

from __future__ import annotations

import builtins
import json
import urllib.error
import urllib.parse
import urllib.request
from dataclasses import dataclass
from typing import Any

from nexus_intelligence.sdk.exceptions import (
    NexusSdkError,
    ServerError,
    error_from_http,
)
from nexus_intelligence.sdk.exceptions import (
    TimeoutError as SdkTimeoutError,
)


def _quote(seg: str) -> str:
    return urllib.parse.quote(seg, safe="")


@dataclass(frozen=True, slots=True)
class ClientConfig:
    """Configuration for connecting to a NexusDB HTTP server."""

    base_url: str
    api_key: str | None = None
    timeout: float = 15.0


class CollectionHandle:
    """Handle for CRUD, query, index, and schema operations on one collection."""

    def __init__(self, client: NexusClient, db_name: str, collection_name: str) -> None:
        self._client = client
        self._db = db_name
        self._col = collection_name

    @property
    def name(self) -> str:
        """Collection name."""
        return self._col

    def _base(self) -> str:
        return f"/v1/databases/{_quote(self._db)}/collections/{_quote(self._col)}"

    def insert(self, document: dict[str, Any]) -> dict[str, Any]:
        """Insert a single JSON document; returns `{_id, warnings?}`."""
        return self._client._request("POST", f"{self._base()}/documents", json_body=document)

    def insert_batch(
        self,
        documents: list[dict[str, Any]],
        *,
        idempotency: str = "skip",
    ) -> dict[str, Any]:
        """Insert a batch of documents atomically inside a WAL transaction."""
        return self._client._request(
            "POST",
            f"{self._base()}/documents/batch",
            json_body={"documents": documents, "idempotency": idempotency},
        )

    def get(self, doc_id: str) -> dict[str, Any]:
        """Fetch one document by `_id`."""
        return self._client._request("GET", f"{self._base()}/documents/{_quote(doc_id)}")

    def update(self, doc_id: str, patch: dict[str, Any]) -> dict[str, Any]:
        """Patch or apply `$set`/`$unset` update to a document by `_id`."""
        return self._client._request(
            "PATCH",
            f"{self._base()}/documents/{_quote(doc_id)}",
            json_body=patch,
        )

    def delete(self, doc_id: str) -> dict[str, Any]:
        """Delete one document by `_id`."""
        return self._client._request("DELETE", f"{self._base()}/documents/{_quote(doc_id)}")

    def query(
        self,
        *,
        filter: dict[str, Any] | None = None,  # noqa: A002
        projection: dict[str, int] | None = None,
        sort: dict[str, int] | None = None,
        limit: int = 20,
        skip: int = 0,
        operation: str = "find",
    ) -> dict[str, Any]:
        """Execute a structured query (`find` or `explain`) on the server."""
        body: dict[str, Any] = {
            "operation": operation,
            "filter": filter or {},
            "limit": limit,
            "skip": skip,
        }
        if projection is not None:
            body["projection"] = projection
        if sort is not None:
            body["sort"] = sort
        return self._client._request("POST", f"{self._base()}/query", json_body=body)

    def find(
        self,
        filter: dict[str, Any] | None = None,  # noqa: A002
        *,
        projection: dict[str, int] | None = None,
        sort: dict[str, int] | None = None,
        limit: int = 20,
        skip: int = 0,
    ) -> list[dict[str, Any]]:
        """Execute a `find` query and return matching documents."""
        res = self.query(
            filter=filter,
            projection=projection,
            sort=sort,
            limit=limit,
            skip=skip,
            operation="find",
        )
        return list(res.get("documents", []))

    def explain(
        self,
        filter: dict[str, Any] | None = None,  # noqa: A002
        *,
        sort: dict[str, int] | None = None,
        limit: int = 20,
        skip: int = 0,
    ) -> dict[str, Any]:
        """Return server query plan telemetry without transferring document payloads."""
        res = self.query(
            filter=filter,
            sort=sort,
            limit=limit,
            skip=skip,
            operation="explain",
        )
        return dict(res.get("explain", {}))

    def list_indexes(self) -> list[dict[str, Any]]:
        """List secondary indexes registered on the collection."""
        res = self._client._request("GET", f"{self._base()}/indexes")
        return list(res.get("indexes", []))

    def create_index(
        self,
        name: str,
        field_path: str,
        *,
        index_type: str = "hash",
        unique: bool = False,
    ) -> dict[str, Any]:
        """Create a secondary index (`hash` or `btree`)."""
        return self._client._request(
            "POST",
            f"{self._base()}/indexes",
            json_body={
                "name": name,
                "field_path": field_path,
                "type": index_type,
                "unique": unique,
            },
        )

    def drop_index(self, name: str) -> dict[str, Any]:
        """Drop a secondary index by name."""
        return self._client._request("DELETE", f"{self._base()}/indexes/{_quote(name)}")

    def schema(self) -> dict[str, Any]:
        """Inspect observed and enforced schema metadata."""
        return self._client._request("GET", f"{self._base()}/schema")

    def set_schema_rules(self, enforced_schema: dict[str, Any]) -> dict[str, Any]:
        """Set enforced validation mode and field rules (admin)."""
        return self._client._request(
            "PUT", f"{self._base()}/schema/rules", json_body=enforced_schema
        )

    def drift_events(self) -> list[dict[str, Any]]:
        """Retrieve observed schema drift history."""
        res = self._client._request("GET", f"{self._base()}/schema/drift")
        return list(res.get("drift_events", []))

    def semantic_index(
        self,
        *,
        text_fields: list[str] | None = None,
        provider: str = "local",
        model_id: str | None = None,
        model_version: str = "v1",
        dimension: int = 128,
        base_url: str | None = None,
    ) -> dict[str, Any]:
        """Build or incrementally update semantic vector index for this collection."""
        payload: dict[str, Any] = {
            "database": self._db,
            "collection": self._col,
            "provider": provider,
            "model_version": model_version,
            "dimension": dimension,
        }
        if text_fields is not None:
            payload["text_fields"] = text_fields
        if model_id is not None:
            payload["model_id"] = model_id
        if base_url is not None:
            payload["base_url"] = base_url
        return self._client._request("POST", "/v1/semantic/index", json_body=payload)

    def semantic_reindex(
        self,
        *,
        text_fields: list[str] | None = None,
        provider: str = "local",
        model_id: str | None = None,
        model_version: str = "v2",
        dimension: int = 128,
        base_url: str | None = None,
    ) -> dict[str, Any]:
        """Rebuild semantic vectors cleanly under a new embedding model or dimension."""
        payload: dict[str, Any] = {
            "database": self._db,
            "collection": self._col,
            "provider": provider,
            "model_version": model_version,
            "dimension": dimension,
        }
        if text_fields is not None:
            payload["text_fields"] = text_fields
        if model_id is not None:
            payload["model_id"] = model_id
        if base_url is not None:
            payload["base_url"] = base_url
        return self._client._request("POST", "/v1/semantic/reindex", json_body=payload)

    def semantic_search(
        self,
        query: str,
        *,
        top_k: int = 5,
        filter: dict[str, Any] | None = None,  # noqa: A002
        refresh_stale: bool = True,
        provider: str = "local",
        model_id: str | None = None,
        model_version: str = "v1",
        dimension: int = 128,
    ) -> dict[str, Any]:
        """Execute hybrid semantic search backed by authoritative DB document fetch."""
        payload: dict[str, Any] = {
            "database": self._db,
            "collection": self._col,
            "query": query,
            "top_k": top_k,
            "refresh_stale": refresh_stale,
            "provider": provider,
            "model_version": model_version,
            "dimension": dimension,
        }
        if filter is not None:
            payload["filter"] = filter
        if model_id is not None:
            payload["model_id"] = model_id
        return self._client._request("POST", "/v1/semantic/search", json_body=payload)

    def semantic_status(self) -> dict[str, Any]:
        """Return semantic index metadata for this collection."""
        qs = urllib.parse.urlencode({"database": self._db, "collection": self._col})
        return self._client._request("GET", f"/v1/semantic/status?{qs}")

    def recommend_indexes(
        self, *, sample_queries: list[dict[str, Any]] | None = None
    ) -> dict[str, Any]:
        """Fetch recommendation-only index advice for this collection."""
        payload: dict[str, Any] = {"database": self._db, "collection": self._col}
        if sample_queries is not None:
            payload["sample_queries"] = sample_queries
        return self._client._request("POST", "/v1/recommendations/indexes", json_body=payload)


class DatabaseHandle:
    """Handle for managing collections and checkpoints within one database."""

    def __init__(self, client: NexusClient, name: str) -> None:
        self._client = client
        self._name = name

    @property
    def name(self) -> str:
        """Database name."""
        return self._name

    def _base(self) -> str:
        return f"/v1/databases/{_quote(self._name)}"

    def list_collections(self) -> list[str]:
        """List visible collections in this database."""
        res = self._client._request("GET", f"{self._base()}/collections")
        return list(res.get("collections", []))

    def create_collection(self, name: str) -> CollectionHandle:
        """Create a collection and return its handle (admin)."""
        self._client._request("POST", f"{self._base()}/collections", json_body={"name": name})
        return CollectionHandle(self._client, self._name, name)

    def drop_collection(self, name: str) -> dict[str, Any]:
        """Drop a collection by name (admin)."""
        return self._client._request("DELETE", f"{self._base()}/collections/{_quote(name)}")

    def collection(self, name: str) -> CollectionHandle:
        """Obtain a CollectionHandle for an existing collection."""
        return CollectionHandle(self._client, self._name, name)

    def checkpoint(self) -> dict[str, Any]:
        """Trigger a WAL checkpoint on this database (admin)."""
        return self._client._request("POST", f"{self._base()}/checkpoint", json_body={})

    def metrics(self) -> dict[str, Any]:
        """Fetch real storage, WAL, recovery, and collection metrics."""
        return self._client._request("GET", f"{self._base()}/metrics")

    def backup(self, *, name: str | None = None) -> dict[str, Any]:
        """Create a verified SHA-256 backup snapshot on the server (admin)."""
        payload: dict[str, Any] = {}
        if name is not None:
            payload["name"] = name
        return self._client._request("POST", f"{self._base()}/backup", json_body=payload)


class NexusClient:
    """High-level client for the NexusDB versioned HTTP API."""

    def __init__(
        self,
        base_url: str,
        *,
        api_key: str | None = None,
        timeout: float = 15.0,
    ) -> None:
        self.config = ClientConfig(
            base_url=base_url.rstrip("/"),
            api_key=api_key,
            timeout=timeout,
        )

    def __enter__(self) -> NexusClient:
        return self

    def __exit__(self, *args: object) -> None:
        return None

    def _request(
        self,
        method: str,
        path: str,
        *,
        json_body: dict[str, Any] | None = None,
        raw_body: bytes | None = None,
    ) -> dict[str, Any]:
        url = f"{self.config.base_url}{path}"
        headers: dict[str, str] = {"User-Agent": "NexusDB-Python-SDK/1.0"}
        if self.config.api_key:
            headers["Authorization"] = f"Bearer {self.config.api_key}"

        data: bytes | None = raw_body
        if json_body is not None:
            data = json.dumps(json_body).encode("utf-8")
            headers["Content-Type"] = "application/json"
        elif raw_body is not None:
            headers["Content-Type"] = "application/json"

        req = urllib.request.Request(url, data=data, method=method, headers=headers)
        try:
            with urllib.request.urlopen(req, timeout=self.config.timeout) as resp:  # noqa: S310
                text = resp.read().decode("utf-8")
                return json.loads(text) if text else {}
        except urllib.error.HTTPError as exc:
            raw_err = exc.read().decode("utf-8", errors="replace")
            try:
                err_json = json.loads(raw_err).get("error", {})
                raise error_from_http(
                    exc.code,
                    str(err_json.get("code", f"HTTP_{exc.code}")),
                    str(err_json.get("message", exc.reason)),
                    str(err_json.get("detail", "")),
                ) from exc
            except json.JSONDecodeError as dec_exc:
                raise error_from_http(
                    exc.code, f"HTTP_{exc.code}", raw_err or str(exc.reason)
                ) from dec_exc
        except builtins.TimeoutError as exc:
            raise SdkTimeoutError("Request timed out", code="TIMEOUT", status_code=408) from exc
        except urllib.error.URLError as exc:
            if isinstance(exc.reason, builtins.TimeoutError):
                raise SdkTimeoutError("Request timed out", code="TIMEOUT", status_code=408) from exc
            raise ServerError(
                f"Failed to connect to server: {exc.reason}", code="CONNECTION_ERROR"
            ) from exc
        except NexusSdkError:
            raise
        except Exception as exc:
            raise ServerError(
                f"Unexpected SDK transport error: {exc}", code="TRANSPORT_ERROR"
            ) from exc

    def health(self) -> dict[str, Any]:
        """Query server health status."""
        return self._request("GET", "/v1/health")

    def auth_me(self) -> dict[str, Any]:
        """Inspect authenticated principal identity and RBAC role."""
        return self._request("GET", "/v1/auth/me")

    def openapi(self) -> dict[str, Any]:
        """Fetch server OpenAPI v3 specification."""
        return self._request("GET", "/v1/openapi.json")

    def list_databases(self) -> list[str]:
        """List accessible databases."""
        res = self._request("GET", "/v1/databases")
        return list(res.get("databases", []))

    def create_database(self, name: str) -> DatabaseHandle:
        """Create a persistent database on the server (admin)."""
        self._request("POST", "/v1/databases", json_body={"name": name})
        return DatabaseHandle(self, name)

    def database(self, name: str) -> DatabaseHandle:
        """Return a DatabaseHandle for an existing database."""
        return DatabaseHandle(self, name)

    def start_ingestion_job(
        self,
        database: str,
        collection: str,
        *,
        source_path: str | None = None,
        source_type: str | None = None,
        documents: list[dict[str, Any]] | None = None,
        batch_size: int = 500,
        idempotency: str = "skip",
        idempotency_key: str | None = None,
        job_id: str | None = None,
    ) -> dict[str, Any]:
        """Trigger an audited ingestion job via `/v1/ingestion/jobs`."""
        payload: dict[str, Any] = {
            "database": database,
            "collection": collection,
            "batch_size": batch_size,
            "idempotency": idempotency,
        }
        if source_path is not None:
            payload["source_path"] = source_path
        if source_type is not None:
            payload["source_type"] = source_type
        if documents is not None:
            payload["documents"] = documents
        if idempotency_key is not None:
            payload["idempotency_key"] = idempotency_key
        if job_id is not None:
            payload["job_id"] = job_id
        return self._request("POST", "/v1/ingestion/jobs", json_body=payload)

    def get_ingestion_job(self, job_id: str) -> dict[str, Any]:
        """Fetch persisted ingestion job report and counters."""
        return self._request("GET", f"/v1/ingestion/jobs/{_quote(job_id)}")

    def list_ingestion_jobs(self) -> list[dict[str, Any]]:
        """List ingestion jobs recorded on the API gateway."""
        res = self._request("GET", "/v1/ingestion/jobs")
        return list(res.get("jobs", []))

    def preview_ingestion(
        self,
        database: str,
        collection: str,
        *,
        content: str | None = None,
        source_format: str = "jsonl",
        documents: list[dict[str, Any]] | None = None,
        limit: int = 25,
    ) -> dict[str, Any]:
        """Dry-run normalize and preview schema fit for ingestion data without writing."""
        payload: dict[str, Any] = {
            "database": database,
            "collection": collection,
            "format": source_format,
            "limit": limit,
        }
        if content is not None:
            payload["content"] = content
        if documents is not None:
            payload["documents"] = documents
        return self._request("POST", "/v1/ingestion/preview", json_body=payload)

    def agent_run(
        self,
        database: str,
        goal: str,
        *,
        collection: str | None = None,
        allowed_tools: list[str] | None = None,
        approved_actions: list[dict[str, Any]] | None = None,
        max_steps: int = 6,
        max_seconds: float = 25.0,
        max_tokens: int = 8000,
    ) -> dict[str, Any]:
        """Execute a bounded controlled agent workflow against `/v1/agent/run`."""
        payload: dict[str, Any] = {
            "database": database,
            "goal": goal,
            "max_steps": max_steps,
            "max_seconds": max_seconds,
            "max_tokens": max_tokens,
        }
        if collection is not None:
            payload["collection"] = collection
        if allowed_tools is not None:
            payload["allowed_tools"] = allowed_tools
        if approved_actions is not None:
            payload["approved_actions"] = approved_actions
        return self._request("POST", "/v1/agent/run", json_body=payload)

    def ai_query(
        self,
        database: str,
        question: str,
        *,
        allowed_collections: list[str] | None = None,
        max_limit: int = 20,
        model: str | None = None,
    ) -> dict[str, Any]:
        """Execute natural-language AI query via `/v1/ai/query`."""
        payload: dict[str, Any] = {
            "database": database,
            "question": question,
            "max_limit": max_limit,
        }
        if allowed_collections is not None:
            payload["allowed_collections"] = allowed_collections
        if model is not None:
            payload["model"] = model
        return self._request("POST", "/v1/ai/query", json_body=payload)

    def ai_explain_schema(
        self,
        database: str,
        collection: str,
        *,
        offline: bool = False,
        model: str | None = None,
    ) -> dict[str, Any]:
        """Analyze schema drift and propose mappings via `/v1/ai/schema`."""
        payload: dict[str, Any] = {
            "database": database,
            "collection": collection,
            "offline": offline,
        }
        if model is not None:
            payload["model"] = model
        return self._request("POST", "/v1/ai/schema", json_body=payload)
