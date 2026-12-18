"""Semantic search orchestrator enforcing vector/model integrity & authoritative DB fetch."""

from __future__ import annotations

import threading
import time
import urllib.parse
from datetime import UTC, datetime
from typing import Any, Protocol

from nexus_intelligence.semantic.models import (
    DimensionMismatchError,
    EmbeddingIndexConfig,
    EmbeddingRecord,
    ModelVersionMismatchError,
    SemanticError,
    SemanticHit,
    SemanticIndexStats,
    SemanticSearchResult,
)
from nexus_intelligence.semantic.providers import EmbeddingProvider
from nexus_intelligence.semantic.store import (
    SemanticIndexStore,
    compute_content_hash,
    cosine_similarity,
    extract_canonical_text,
    matches_metadata_filter,
)


def _utc_now_iso() -> str:
    return datetime.now(UTC).strftime("%Y-%m-%dT%H:%M:%SZ")


def _quote(seg: str) -> str:
    return urllib.parse.quote(seg, safe="")


class AuthoritativeStoreAdapter(Protocol):
    """Abstraction fetching authoritative documents from the core NexusDB engine."""

    def list_documents(
        self, database: str, collection: str, *, limit: int = 1000, skip: int = 0
    ) -> list[dict[str, Any]]: ...

    def get_document(
        self, database: str, collection: str, doc_id: str
    ) -> dict[str, Any] | None: ...


class GatewayStoreAdapter:
    """Authoritative document fetcher calling `EngineHttpProxy.json_call`."""

    def __init__(self, proxy: Any, headers: dict[str, str]) -> None:
        self._proxy = proxy
        self._headers = headers

    def list_documents(
        self, database: str, collection: str, *, limit: int = 1000, skip: int = 0
    ) -> list[dict[str, Any]]:
        status, body = self._proxy.json_call(
            "POST",
            f"/v1/databases/{_quote(database)}/collections/{_quote(collection)}/query",
            headers=self._headers,
            payload={"operation": "find", "filter": {}, "limit": limit, "skip": skip},
        )
        if status != 200:
            msg = body.get("error", {}).get("message", "Failed listing documents from database")
            raise SemanticError(f"Engine query failed ({status}): {msg}")
        return list(body.get("documents", []))

    def get_document(self, database: str, collection: str, doc_id: str) -> dict[str, Any] | None:
        status, body = self._proxy.json_call(
            "GET",
            (
                f"/v1/databases/{_quote(database)}/collections/{_quote(collection)}"
                f"/documents/{_quote(doc_id)}"
            ),
            headers=self._headers,
        )
        if status == 404:
            return None
        if status != 200:
            msg = body.get("error", {}).get("message", "Failed reading document from database")
            raise SemanticError(f"Engine document fetch failed ({status}): {msg}")
        return body


class SemanticSearchService:
    """Thread-safe semantic indexing, re-embedding, invalidation, and hybrid retrieval."""

    def __init__(self, store: SemanticIndexStore) -> None:
        self._store = store
        self._lock = threading.Lock()

    def stats(self, database: str, collection: str) -> SemanticIndexStats:
        with self._lock:
            loaded = self._store.load(database, collection)
        if loaded is None:
            return SemanticIndexStats(database=database, collection=collection, indexed=False)
        cfg, recs, updated_at = loaded
        return SemanticIndexStats(
            database=database,
            collection=collection,
            indexed=True,
            model_id=cfg.model_id,
            model_version=cfg.model_version,
            dimension=cfg.dimension,
            vector_count=len(recs),
            text_fields=list(cfg.text_fields),
            updated_at=updated_at,
        )

    def _validate_provider_against_config(
        self, provider: EmbeddingProvider, cfg: EmbeddingIndexConfig
    ) -> None:
        if provider.dimension != cfg.dimension:
            raise DimensionMismatchError(
                f"Provider dimension {provider.dimension} != index dimension {cfg.dimension}"
            )
        if provider.model_id != cfg.model_id or provider.model_version != cfg.model_version:
            raise ModelVersionMismatchError(
                f"Provider {provider.model_id}:{provider.model_version} does not match "
                f"index {cfg.model_id}:{cfg.model_version}; run reindex first"
            )

    def index_collection(
        self,
        db_adapter: AuthoritativeStoreAdapter,
        database: str,
        collection: str,
        provider: EmbeddingProvider,
        *,
        text_fields: tuple[str, ...] = (),
        batch_size: int = 250,
    ) -> SemanticIndexStats:
        """Index (or incrementally sync) documents from DB using `provider`."""
        docs: list[dict[str, Any]] = []
        skip = 0
        while True:
            page = db_adapter.list_documents(database, collection, limit=batch_size, skip=skip)
            if not page:
                break
            docs.extend(page)
            if len(page) < batch_size:
                break
            skip += len(page)

        with self._lock:
            existing = self._store.load(database, collection)
            if existing is not None:
                cfg, existing_recs, _ = existing
                self._validate_provider_against_config(provider, cfg)
                eff_fields = cfg.text_fields if not text_fields else text_fields
                if eff_fields != cfg.text_fields:
                    cfg = EmbeddingIndexConfig(
                        database=database,
                        collection=collection,
                        model_id=cfg.model_id,
                        model_version=cfg.model_version,
                        dimension=cfg.dimension,
                        text_fields=eff_fields,
                    )
                    existing_recs = {}
            else:
                cfg = EmbeddingIndexConfig(
                    database=database,
                    collection=collection,
                    model_id=provider.model_id,
                    model_version=provider.model_version,
                    dimension=provider.dimension,
                    text_fields=text_fields,
                )
                existing_recs = {}

            new_records: dict[str, EmbeddingRecord] = {}
            to_embed_ids: list[str] = []
            to_embed_hashes: list[str] = []
            to_embed_texts: list[str] = []
            for doc in docs:
                doc_id = str(doc.get("_id", ""))
                if not doc_id:
                    continue
                chash = compute_content_hash(doc, cfg.text_fields)
                prev = existing_recs.get(doc_id)
                if prev is not None and prev.content_hash == chash:
                    new_records[doc_id] = prev
                else:
                    to_embed_ids.append(doc_id)
                    to_embed_hashes.append(chash)
                    to_embed_texts.append(extract_canonical_text(doc, cfg.text_fields))

            if to_embed_texts:
                vectors = provider.embed_texts(to_embed_texts)
                if len(vectors) != len(to_embed_ids):
                    raise SemanticError("Embedding provider returned mismatched batch count")
                now = _utc_now_iso()
                for doc_id, chash, vec in zip(to_embed_ids, to_embed_hashes, vectors, strict=True):
                    if len(vec) != cfg.dimension:
                        raise DimensionMismatchError(
                            f"Embedding length {len(vec)} != configured dimension {cfg.dimension}"
                        )
                    new_records[doc_id] = EmbeddingRecord(
                        doc_id=doc_id,
                        vector=vec,
                        content_hash=chash,
                        model_id=cfg.model_id,
                        model_version=cfg.model_version,
                        updated_at=now,
                    )

            updated_at = self._store.save(cfg, new_records)
            return SemanticIndexStats(
                database=database,
                collection=collection,
                indexed=True,
                model_id=cfg.model_id,
                model_version=cfg.model_version,
                dimension=cfg.dimension,
                vector_count=len(new_records),
                text_fields=list(cfg.text_fields),
                updated_at=updated_at,
            )

    def reindex(
        self,
        db_adapter: AuthoritativeStoreAdapter,
        database: str,
        collection: str,
        provider: EmbeddingProvider,
        *,
        text_fields: tuple[str, ...] = (),
        batch_size: int = 250,
    ) -> SemanticIndexStats:
        """Rebuild embeddings completely under a new model, version, or dimension."""
        docs: list[dict[str, Any]] = []
        skip = 0
        while True:
            page = db_adapter.list_documents(database, collection, limit=batch_size, skip=skip)
            if not page:
                break
            docs.extend(page)
            if len(page) < batch_size:
                break
            skip += len(page)

        texts: list[str] = []
        ids: list[str] = []
        hashes: list[str] = []
        for doc in docs:
            doc_id = str(doc.get("_id", ""))
            if not doc_id:
                continue
            ids.append(doc_id)
            hashes.append(compute_content_hash(doc, text_fields))
            texts.append(extract_canonical_text(doc, text_fields))

        vectors = provider.embed_texts(texts) if texts else []
        if len(vectors) != len(ids):
            raise SemanticError("Embedding provider returned mismatched batch count on reindex")

        cfg = EmbeddingIndexConfig(
            database=database,
            collection=collection,
            model_id=provider.model_id,
            model_version=provider.model_version,
            dimension=provider.dimension,
            text_fields=text_fields,
        )
        now = _utc_now_iso()
        records: dict[str, EmbeddingRecord] = {}
        for doc_id, chash, vec in zip(ids, hashes, vectors, strict=True):
            if len(vec) != cfg.dimension:
                raise DimensionMismatchError(
                    f"Embedding length {len(vec)} != configured dimension {cfg.dimension}"
                )
            records[doc_id] = EmbeddingRecord(
                doc_id=doc_id,
                vector=vec,
                content_hash=chash,
                model_id=cfg.model_id,
                model_version=cfg.model_version,
                updated_at=now,
            )

        with self._lock:
            updated_at = self._store.save(cfg, records)
        return SemanticIndexStats(
            database=database,
            collection=collection,
            indexed=True,
            model_id=cfg.model_id,
            model_version=cfg.model_version,
            dimension=cfg.dimension,
            vector_count=len(records),
            text_fields=list(cfg.text_fields),
            updated_at=updated_at,
        )

    def search(
        self,
        db_adapter: AuthoritativeStoreAdapter,
        database: str,
        collection: str,
        query_text: str,
        provider: EmbeddingProvider,
        *,
        top_k: int = 5,
        metadata_filter: dict[str, Any] | None = None,
        refresh_stale: bool = True,
    ) -> SemanticSearchResult:
        """Run exact vector search joined with authoritative DB fetch & hybrid metadata filters."""
        if top_k <= 0:
            raise ValueError("top_k must be positive")
        t0 = time.perf_counter()

        with self._lock:
            loaded = self._store.load(database, collection)
        if loaded is None:
            raise SemanticError(f"Semantic index has not been built for '{database}.{collection}'")
        cfg, records, _ = loaded
        self._validate_provider_against_config(provider, cfg)

        q_vecs = provider.embed_texts([query_text])
        if not q_vecs:
            raise SemanticError("Embedding provider returned no query vector")
        q_vec = q_vecs[0]
        if len(q_vec) != cfg.dimension:
            raise DimensionMismatchError(
                f"Query embedding dimension {len(q_vec)} != index dimension {cfg.dimension}"
            )

        scored: list[tuple[float, str]] = []
        for rec in records.values():
            sim = cosine_similarity(q_vec, rec.vector)
            scored.append((sim, rec.doc_id))
        scored.sort(key=lambda item: (-item[0], item[1]))

        purged_deleted = 0
        refreshed_stale = 0
        invalidated_stale = 0
        hits: list[SemanticHit] = []
        mutated_store = False

        # Validate top candidates against authoritative database documents.
        for sim, doc_id in scored:
            auth_doc = db_adapter.get_document(database, collection, doc_id)
            if auth_doc is None:
                records.pop(doc_id, None)
                purged_deleted += 1
                mutated_store = True
                continue

            rec = records[doc_id]
            live_hash = compute_content_hash(auth_doc, cfg.text_fields)
            hit_score = sim
            stale_refreshed = False

            if live_hash != rec.content_hash:
                if refresh_stale:
                    text = extract_canonical_text(auth_doc, cfg.text_fields)
                    fresh_vecs = provider.embed_texts([text])
                    if not fresh_vecs or len(fresh_vecs[0]) != cfg.dimension:
                        raise DimensionMismatchError("Re-embedded vector dimension mismatch")
                    records[doc_id] = EmbeddingRecord(
                        doc_id=doc_id,
                        vector=fresh_vecs[0],
                        content_hash=live_hash,
                        model_id=cfg.model_id,
                        model_version=cfg.model_version,
                        updated_at=_utc_now_iso(),
                    )
                    hit_score = cosine_similarity(q_vec, fresh_vecs[0])
                    refreshed_stale += 1
                    stale_refreshed = True
                    mutated_store = True
                else:
                    records.pop(doc_id, None)
                    invalidated_stale += 1
                    mutated_store = True
                    continue

            if not matches_metadata_filter(auth_doc, metadata_filter):
                continue

            hits.append(
                SemanticHit(
                    doc_id=doc_id,
                    score=hit_score,
                    document=auth_doc,
                    stale_refreshed=stale_refreshed,
                    model_id=cfg.model_id,
                    model_version=cfg.model_version,
                )
            )
            if len(hits) >= top_k and not metadata_filter:
                # We may want top_k sorted cleanly; if any stale items re-scored higher/lower,
                # keep scanning small tail if refresh_stale happened.
                if refreshed_stale == 0:
                    break

        hits.sort(key=lambda h: (-h.score, h.doc_id))
        if len(hits) > top_k:
            hits = hits[:top_k]

        if mutated_store:
            with self._lock:
                self._store.save(cfg, records)

        elapsed_ms = (time.perf_counter() - t0) * 1000.0
        return SemanticSearchResult(
            database=database,
            collection=collection,
            query=query_text,
            hits=hits,
            total_candidates=len(scored),
            purged_deleted=purged_deleted,
            refreshed_stale=refreshed_stale,
            invalidated_stale=invalidated_stale,
            model_id=cfg.model_id,
            model_version=cfg.model_version,
            dimension=cfg.dimension,
            latency_ms=elapsed_ms,
        )
