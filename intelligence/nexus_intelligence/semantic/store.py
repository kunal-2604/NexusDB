"""Persistent exact-scan vector index store and metadata filter matcher."""

from __future__ import annotations

import hashlib
import json
import math
import os
import tempfile
from datetime import UTC, datetime
from pathlib import Path
from typing import Any

from nexus_intelligence.semantic.models import (
    DimensionMismatchError,
    EmbeddingIndexConfig,
    EmbeddingRecord,
    ModelVersionMismatchError,
)


def _utc_now_iso() -> str:
    return datetime.now(UTC).strftime("%Y-%m-%dT%H:%M:%SZ")


def _extract_path_value(doc: dict[str, Any], field_path: str) -> Any:
    cur: Any = doc
    for seg in field_path.split("."):
        if not isinstance(cur, dict) or seg not in cur:
            return None
        cur = cur[seg]
    return cur


def _flatten_strings(value: Any, out: list[str]) -> None:
    if isinstance(value, str):
        stripped = value.strip()
        if stripped:
            out.append(stripped)
    elif isinstance(value, int | float) and not isinstance(value, bool):
        out.append(str(value))
    elif isinstance(value, list):
        for item in value:
            _flatten_strings(item, out)
    elif isinstance(value, dict):
        for k in sorted(value.keys()):
            if k == "_id":
                continue
            _flatten_strings(value[k], out)


def extract_canonical_text(
    doc: dict[str, Any],
    text_fields: tuple[str, ...] = (),
) -> str:
    """Extract deterministic searchable text from a document."""
    parts: list[str] = []
    if text_fields:
        for fpath in text_fields:
            val = _extract_path_value(doc, fpath)
            if val is not None:
                _flatten_strings(val, parts)
    else:
        _flatten_strings(doc, parts)
    return " ".join(parts)


def compute_content_hash(
    doc: dict[str, Any],
    text_fields: tuple[str, ...] = (),
) -> str:
    """Compute SHA-256 over canonical document content for stale-embedding detection."""
    if text_fields:
        projected = {f: _extract_path_value(doc, f) for f in text_fields}
    else:
        projected = {k: v for k, v in doc.items() if k != "_id"}
    canonical = json.dumps(projected, sort_keys=True, ensure_ascii=True, separators=(",", ":"))
    return hashlib.sha256(canonical.encode("utf-8")).hexdigest()


def _compare_numeric_or_str(a: Any, b: Any, op: str) -> bool:
    if a is None or b is None:
        return False
    if isinstance(a, bool) != isinstance(b, bool):
        return False
    try:
        if op == "$gt":
            return bool(a > b)
        if op == "$gte":
            return bool(a >= b)
        if op == "$lt":
            return bool(a < b)
        if op == "$lte":
            return bool(a <= b)
    except TypeError:
        return False
    return False


def matches_metadata_filter(doc: dict[str, Any], flt: dict[str, Any] | None) -> bool:
    """Evaluate a NexusDB-style structured metadata filter against an authoritative document."""
    if not flt:
        return True
    for key, expected in flt.items():
        if key == "$and":
            if not isinstance(expected, list) or not all(
                matches_metadata_filter(doc, sub) for sub in expected if isinstance(sub, dict)
            ):
                return False
            continue
        if key == "$or":
            if not isinstance(expected, list) or not any(
                matches_metadata_filter(doc, sub) for sub in expected if isinstance(sub, dict)
            ):
                return False
            continue

        actual = _extract_path_value(doc, key)
        if isinstance(expected, dict) and any(k.startswith("$") for k in expected):
            for op, operand in expected.items():
                if op == "$eq":
                    if actual != operand:
                        return False
                elif op == "$ne":
                    if actual == operand:
                        return False
                elif op == "$in":
                    if not isinstance(operand, list) or actual not in operand:
                        return False
                elif op == "$nin":
                    if isinstance(operand, list) and actual in operand:
                        return False
                elif op in ("$gt", "$gte", "$lt", "$lte"):
                    if not _compare_numeric_or_str(actual, operand, op):
                        return False
                else:
                    raise ValueError(f"Unsupported filter operator '{op}'")
        else:
            if actual != expected:
                return False
    return True


def cosine_similarity(a: list[float], b: list[float]) -> float:
    """Compute exact cosine similarity between two equal-dimension vectors."""
    if len(a) != len(b):
        raise DimensionMismatchError(f"Vector dimension {len(a)} does not match {len(b)}")
    dot = 0.0
    na = 0.0
    nb = 0.0
    for va, vb in zip(a, b, strict=True):
        dot += va * vb
        na += va * va
        nb += vb * vb
    if na <= 1e-12 or nb <= 1e-12:
        return 0.0
    return dot / (math.sqrt(na) * math.sqrt(nb))


class SemanticIndexStore:
    """Atomic file-backed exact vector index store partitioned by `(database, collection)`."""

    FORMAT_VERSION = 1

    def __init__(self, root_dir: str | Path) -> None:
        self._root = Path(root_dir)
        self._root.mkdir(parents=True, exist_ok=True)

    @staticmethod
    def _safe_key(name: str) -> str:
        return "".join(c if c.isalnum() or c in ("-", "_") else "_" for c in name)

    def _index_path(self, database: str, collection: str) -> Path:
        return (
            self._root / f"{self._safe_key(database)}__{self._safe_key(collection)}.semantic.json"
        )

    def load(
        self, database: str, collection: str
    ) -> tuple[EmbeddingIndexConfig, dict[str, EmbeddingRecord], str] | None:
        path = self._index_path(database, collection)
        if not path.is_file():
            return None
        payload = json.loads(path.read_text(encoding="utf-8"))
        if int(payload.get("format_version", 0)) != self.FORMAT_VERSION:
            raise ValueError("Unsupported semantic index file format version")
        cfg = EmbeddingIndexConfig.from_dict(payload["config"])
        recs: dict[str, EmbeddingRecord] = {}
        for item in payload.get("records", []):
            rec = EmbeddingRecord.from_dict(item)
            recs[rec.doc_id] = rec
        updated_at = str(payload.get("updated_at", ""))
        return cfg, recs, updated_at

    def save(
        self,
        config: EmbeddingIndexConfig,
        records: dict[str, EmbeddingRecord],
    ) -> str:
        path = self._index_path(config.database, config.collection)
        now = _utc_now_iso()
        for rec in records.values():
            if len(rec.vector) != config.dimension:
                raise DimensionMismatchError(
                    f"Record '{rec.doc_id}' dimension {len(rec.vector)} != {config.dimension}"
                )
            if rec.model_id != config.model_id or rec.model_version != config.model_version:
                raise ModelVersionMismatchError(
                    f"Record '{rec.doc_id}' version {rec.model_id}:{rec.model_version} "
                    f"!= {config.model_id}:{config.model_version}"
                )
        payload = {
            "format_version": self.FORMAT_VERSION,
            "updated_at": now,
            "config": config.to_dict(),
            "records": [records[k].to_dict() for k in sorted(records.keys())],
        }
        fd, tmp_name = tempfile.mkstemp(prefix=".sem_", suffix=".tmp", dir=str(self._root))
        try:
            with os.fdopen(fd, "w", encoding="utf-8") as fh:
                json.dump(payload, fh, indent=2)
                fh.flush()
                os.fsync(fh.fileno())
            os.replace(tmp_name, path)
        except Exception:
            if os.path.exists(tmp_name):
                os.unlink(tmp_name)
            raise
        return now
