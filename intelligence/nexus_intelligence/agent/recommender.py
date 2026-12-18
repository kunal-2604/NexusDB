"""Deterministic recommendation-only index and query advisor."""

from __future__ import annotations

from dataclasses import dataclass
from typing import Any

_NUMERIC_OR_DATE_HINTS = ("age", "price", "amount", "score", "count", "created", "updated", "time")


@dataclass(frozen=True, slots=True)
class IndexRecommendation:
    """Recommendation-only index suggestion requiring explicit user approval before applying."""

    database: str
    collection: str
    field_path: str
    recommended_type: str
    suggested_name: str
    reason: str
    priority: str
    requires_approval: bool = True

    def to_dict(self) -> dict[str, Any]:
        return {
            "database": self.database,
            "collection": self.collection,
            "field_path": self.field_path,
            "recommended_type": self.recommended_type,
            "suggested_name": self.suggested_name,
            "reason": self.reason,
            "priority": self.priority,
            "requires_approval": self.requires_approval,
            "apply_payload": {
                "name": self.suggested_name,
                "field_path": self.field_path,
                "type": self.recommended_type,
                "unique": False,
            },
        }


def _safe_idx_name(field_path: str, idx_type: str) -> str:
    clean = "".join(c if c.isalnum() or c == "_" else "_" for c in field_path.replace(".", "_"))
    return f"idx_{idx_type}_{clean}"[:64]


def _collect_filter_signals(
    flt: Any,
    eq_counts: dict[str, int],
    range_counts: dict[str, int],
) -> None:
    if not isinstance(flt, dict):
        return
    for key, val in flt.items():
        if key in ("$and", "$or") and isinstance(val, list):
            for sub in val:
                _collect_filter_signals(sub, eq_counts, range_counts)
            continue
        if key == "_id" or key.startswith("$"):
            continue
        if isinstance(val, dict) and any(k.startswith("$") for k in val):
            if any(op in val for op in ("$gt", "$gte", "$lt", "$lte")):
                range_counts[key] = range_counts.get(key, 0) + 1
            elif any(op in val for op in ("$eq", "$in")):
                eq_counts[key] = eq_counts.get(key, 0) + 1
        else:
            eq_counts[key] = eq_counts.get(key, 0) + 1


class IndexRecommender:
    """Produces non-destructive index suggestions from query telemetry and observed schema."""

    @staticmethod
    def recommend(
        database: str,
        collection: str,
        *,
        schema_info: dict[str, Any],
        existing_indexes: list[dict[str, Any]],
        sample_queries: list[dict[str, Any]] | None = None,
        max_recommendations: int = 5,
    ) -> list[IndexRecommendation]:
        covered: dict[str, set[str]] = {"_id": {"hash", "btree"}}
        for idx in existing_indexes:
            fpath = str(idx.get("field_path", ""))
            itype = str(idx.get("type", "")).lower()
            if fpath:
                covered.setdefault(fpath, set()).add(itype)

        eq_counts: dict[str, int] = {}
        range_counts: dict[str, int] = {}
        sort_counts: dict[str, int] = {}

        for q in sample_queries or []:
            if not isinstance(q, dict):
                continue
            _collect_filter_signals(q.get("filter"), eq_counts, range_counts)
            sort_spec = q.get("sort")
            if isinstance(sort_spec, dict):
                for sf in sort_spec:
                    if sf != "_id" and not str(sf).startswith("$"):
                        sort_counts[str(sf)] = sort_counts.get(str(sf), 0) + 1

        candidates: dict[str, tuple[int, str, str, str]] = {}

        # Priority 1: Observed range/sort query workloads -> B+ tree
        for field_path in set(range_counts) | set(sort_counts):
            if "btree" in covered.get(field_path, set()):
                continue
            r_cnt = range_counts.get(field_path, 0)
            s_cnt = sort_counts.get(field_path, 0)
            score = (r_cnt * 3) + (s_cnt * 2) + 10
            reason = (
                f"Appeared in {r_cnt} range filter(s) and {s_cnt} sort clause(s); "
                "a B+ tree index accelerates range scans and ordering."
            )
            candidates[field_path] = (score, "btree", "high", reason)

        # Priority 2: Equality query workloads -> Hash (unless already btree/hash)
        for field_path, cnt in eq_counts.items():
            if field_path in candidates or covered.get(field_path):
                continue
            score = cnt * 2 + 6
            reason = (
                f"Appeared in {cnt} equality filter(s); "
                "a Hash index avoids full collection scans for point lookups."
            )
            candidates[field_path] = (score, "hash", "high", reason)

        # Priority 3: Schema-driven heuristics when query history is sparse
        observed = schema_info.get("observed", schema_info)
        total_docs = int(observed.get("document_count", 0))
        fields = observed.get("fields", {})
        if isinstance(fields, dict) and total_docs >= 1:
            for field_path, info in sorted(fields.items()):
                if field_path == "_id" or field_path in candidates or covered.get(field_path):
                    continue
                if not isinstance(info, dict) or info.get("mixed_type"):
                    continue
                freq = int(info.get("present_count", 0))
                if freq * 2 < total_docs:
                    continue
                types = list(info.get("types", []))
                lower_path = field_path.lower()
                if any(t in ("number", "integer", "float") for t in types) or any(
                    h in lower_path for h in _NUMERIC_OR_DATE_HINTS
                ):
                    candidates[field_path] = (
                        3,
                        "btree",
                        "medium",
                        f"Numeric/ordered field present in {freq}/{total_docs} docs; "
                        "B+ tree supports range queries if queried.",
                    )
                elif any(t == "string" for t in types):
                    candidates[field_path] = (
                        2,
                        "hash",
                        "low",
                        f"Consistent scalar string field present in {freq}/{total_docs} docs; "
                        "Hash index accelerates equality lookups if queried.",
                    )

        ranked = sorted(candidates.items(), key=lambda kv: (-kv[1][0], kv[0]))[:max_recommendations]
        return [
            IndexRecommendation(
                database=database,
                collection=collection,
                field_path=fpath,
                recommended_type=itype,
                suggested_name=_safe_idx_name(fpath, itype),
                reason=reason,
                priority=priority,
                requires_approval=True,
            )
            for fpath, (_, itype, priority, reason) in ranked
        ]
