"""Typed tool registry, in-code RBAC & argument validators, and backend adapter."""

from __future__ import annotations

import json
import urllib.parse
from dataclasses import dataclass
from typing import Any, Protocol

from nexus_intelligence.agent.recommender import IndexRecommender
from nexus_intelligence.ingestion.normalizer import normalize_document

_ROLE_RANK = {"reader": 1, "writer": 2, "admin": 3}


class ToolPermissionError(PermissionError):
    """Raised when an agent attempts a tool outside its allowlist or caller role."""


class ToolValidationError(ValueError):
    """Raised when tool arguments fail strict schema or safety checks."""


class ToolExecutionError(RuntimeError):
    """Raised when a backing database tool call fails."""


class ApprovalRequiredError(RuntimeError):
    """Raised when a privileged action lacks explicit user approval."""


@dataclass(frozen=True, slots=True)
class ToolDefinition:
    """Typed specification for one agent-callable NexusDB tool."""

    name: str
    description: str
    privileged: bool
    required_role: str
    required_args: dict[str, type]
    optional_args: dict[str, type]


TOOL_DEFINITIONS: dict[str, ToolDefinition] = {
    "inspect_collection": ToolDefinition(
        name="inspect_collection",
        description="Inspect collection metrics, index list, and bounded sample documents.",
        privileged=False,
        required_role="reader",
        required_args={"database": str, "collection": str},
        optional_args={"sample_limit": int},
    ),
    "get_schema": ToolDefinition(
        name="get_schema",
        description="Retrieve observed schema, enforced rules, and recent drift events.",
        privileged=False,
        required_role="reader",
        required_args={"database": str, "collection": str},
        optional_args={},
    ),
    "preview_ingestion": ToolDefinition(
        name="preview_ingestion",
        description="Dry-run normalize and validate up to 20 candidate documents without writing.",
        privileged=False,
        required_role="reader",
        required_args={"database": str, "collection": str, "documents": list},
        optional_args={},
    ),
    "run_validation": ToolDefinition(
        name="run_validation",
        description="Validate one candidate JSON document against collection schema rules.",
        privileged=False,
        required_role="reader",
        required_args={"database": str, "collection": str, "document": dict},
        optional_args={},
    ),
    "execute_read_only_query": ToolDefinition(
        name="execute_read_only_query",
        description="Execute a bounded read-only find query against a collection.",
        privileged=False,
        required_role="reader",
        required_args={"database": str, "collection": str},
        optional_args={"filter": dict, "projection": dict, "sort": dict, "limit": int},
    ),
    "explain_query": ToolDefinition(
        name="explain_query",
        description="Inspect the query execution plan without scanning all rows.",
        privileged=False,
        required_role="reader",
        required_args={"database": str, "collection": str},
        optional_args={"filter": dict, "sort": dict, "limit": int},
    ),
    "recommend_index": ToolDefinition(
        name="recommend_index",
        description="Generate recommendation-only index suggestions for a collection.",
        privileged=False,
        required_role="reader",
        required_args={"database": str, "collection": str},
        optional_args={"sample_queries": list},
    ),
    "create_index": ToolDefinition(
        name="create_index",
        description=(
            "[PRIVILEGED - requires approval] Create a hash or btree index on a collection."
        ),
        privileged=True,
        required_role="admin",
        required_args={
            "database": str,
            "collection": str,
            "name": str,
            "field_path": str,
            "type": str,
        },
        optional_args={"unique": bool},
    ),
    "update_schema_rules": ToolDefinition(
        name="update_schema_rules",
        description="[PRIVILEGED - requires approval] Update collection validation mode and rules.",
        privileged=True,
        required_role="admin",
        required_args={"database": str, "collection": str, "rules": dict},
        optional_args={},
    ),
    "insert_document": ToolDefinition(
        name="insert_document",
        description="[PRIVILEGED - requires approval] Insert a document into a collection.",
        privileged=True,
        required_role="writer",
        required_args={"database": str, "collection": str, "document": dict},
        optional_args={},
    ),
    "delete_document": ToolDefinition(
        name="delete_document",
        description="[PRIVILEGED - requires approval] Delete a document by _id.",
        privileged=True,
        required_role="writer",
        required_args={"database": str, "collection": str, "doc_id": str},
        optional_args={},
    ),
}

DEFAULT_READ_ONLY_TOOLS: tuple[str, ...] = tuple(
    name for name, td in TOOL_DEFINITIONS.items() if not td.privileged
)
PRIVILEGED_TOOLS: tuple[str, ...] = tuple(
    name for name, td in TOOL_DEFINITIONS.items() if td.privileged
)


def _matches_expected_type(value: Any, expected: type) -> bool:
    if expected is int and isinstance(value, bool):
        return False
    return isinstance(value, expected)


def validate_tool_call(
    tool_name: str,
    arguments: Any,
    *,
    allowed_tools: set[str] | frozenset[str],
    caller_role: str = "reader",
) -> ToolDefinition:
    """Enforce allowlist, RBAC role, and strict typed argument validation in code."""
    td = TOOL_DEFINITIONS.get(tool_name)
    if td is None:
        raise ToolPermissionError(f"Unknown or disallowed tool '{tool_name}'")
    if tool_name not in allowed_tools:
        raise ToolPermissionError(f"Tool '{tool_name}' is not in the active allowlist")

    caller_rank = _ROLE_RANK.get(caller_role.lower(), 0)
    req_rank = _ROLE_RANK.get(td.required_role, 99)
    if caller_rank < req_rank:
        raise ToolPermissionError(
            f"Caller role '{caller_role}' cannot run '{tool_name}' (requires '{td.required_role}')"
        )

    if not isinstance(arguments, dict):
        raise ToolValidationError(f"Arguments for '{tool_name}' must be a JSON object")

    allowed_keys = set(td.required_args) | set(td.optional_args)
    unknown = set(arguments) - allowed_keys
    if unknown:
        raise ToolValidationError(f"Unexpected argument(s) for '{tool_name}': {sorted(unknown)}")

    for arg_name, expected_type in td.required_args.items():
        if arg_name not in arguments:
            raise ToolValidationError(f"Missing required argument '{arg_name}' for '{tool_name}'")
        val = arguments[arg_name]
        if not _matches_expected_type(val, expected_type):
            raise ToolValidationError(
                f"Argument '{arg_name}' for '{tool_name}' must be {expected_type.__name__}"
            )
        if expected_type is str and not val.strip():
            raise ToolValidationError(f"Argument '{arg_name}' for '{tool_name}' must not be blank")

    for arg_name, expected_type in td.optional_args.items():
        if arg_name in arguments and arguments[arg_name] is not None:
            if not _matches_expected_type(arguments[arg_name], expected_type):
                raise ToolValidationError(
                    f"Optional argument '{arg_name}' for '{tool_name}' "
                    f"must be {expected_type.__name__}"
                )

    if tool_name in ("execute_read_only_query", "explain_query", "inspect_collection"):
        lim_key = "sample_limit" if tool_name == "inspect_collection" else "limit"
        if lim_key in arguments:
            lim = int(arguments[lim_key])
            if lim <= 0 or lim > 50:
                raise ToolValidationError(f"'{lim_key}' must be between 1 and 50")

    if tool_name == "preview_ingestion" and len(arguments["documents"]) > 20:
        raise ToolValidationError("'documents' preview is bounded to 20 records")

    if tool_name == "create_index":
        itype = str(arguments["type"]).lower()
        if itype not in ("hash", "btree"):
            raise ToolValidationError("Index 'type' must be 'hash' or 'btree'")

    return td


def canonicalize_action(tool_name: str, arguments: dict[str, Any]) -> str:
    """Produce deterministic canonical signature for exact approval matching."""
    return json.dumps(
        {"tool": tool_name, "arguments": arguments}, sort_keys=True, separators=(",", ":")
    )


def is_action_approved(
    tool_name: str,
    arguments: dict[str, Any],
    approved_actions: list[dict[str, Any]] | None,
) -> bool:
    """Verify explicit caller approval matching both tool name and exact arguments."""
    if not approved_actions:
        return False
    target = canonicalize_action(tool_name, arguments)
    for item in approved_actions:
        if not isinstance(item, dict):
            continue
        t = str(item.get("tool", ""))
        args = item.get("arguments")
        if t == tool_name and isinstance(args, dict):
            if canonicalize_action(t, args) == target:
                return True
    return False


class AgentToolBackend(Protocol):
    """Execution backend interface implemented cleanly for gateway or isolated unit tests."""

    def call_tool(self, tool_name: str, arguments: dict[str, Any]) -> dict[str, Any]: ...


def _quote(seg: str) -> str:
    return urllib.parse.quote(seg, safe="")


def _match_field_type(val: Any) -> str:
    if val is None:
        return "null"
    if isinstance(val, bool):
        return "boolean"
    if isinstance(val, int):
        return "integer"
    if isinstance(val, float):
        return "number"
    if isinstance(val, str):
        return "string"
    if isinstance(val, list):
        return "array"
    if isinstance(val, dict):
        return "object"
    return "unknown"


class GatewayAgentToolBackend:
    """Executes validated agent tools against `EngineHttpProxy` while preserving auth headers."""

    def __init__(self, proxy: Any, headers: dict[str, str]) -> None:
        self._proxy = proxy
        self._headers = headers

    def _req(self, method: str, path: str, payload: dict[str, Any] | None = None) -> dict[str, Any]:
        status, body = self._proxy.json_call(method, path, headers=self._headers, payload=payload)
        if status >= 400:
            err = body.get("error", {}) if isinstance(body, dict) else {}
            msg = str(err.get("message") or f"Database returned HTTP {status}")
            code = str(err.get("code") or "ENGINE_ERROR")
            raise ToolExecutionError(f"{code}: {msg}")
        return body

    def call_tool(self, tool_name: str, arguments: dict[str, Any]) -> dict[str, Any]:
        db = str(arguments["database"])
        col = str(arguments["collection"])
        base = f"/v1/databases/{_quote(db)}/collections/{_quote(col)}"

        if tool_name == "inspect_collection":
            sample_lim = min(int(arguments.get("sample_limit", 5)), 10)
            sch = self._req("GET", f"{base}/schema")
            idxs = self._req("GET", f"{base}/indexes")
            q = self._req(
                "POST",
                f"{base}/query",
                {"operation": "find", "filter": {}, "limit": sample_lim, "skip": 0},
            )
            return {
                "database": db,
                "collection": col,
                "document_count": int(sch.get("observed", {}).get("document_count", 0)),
                "indexes": idxs.get("indexes", []),
                "schema_version": int(sch.get("observed", {}).get("schema_version", 0)),
                "sample_documents": q.get("documents", []),
            }

        if tool_name == "get_schema":
            sch = self._req("GET", f"{base}/schema")
            drift = self._req("GET", f"{base}/schema/drift")
            return {**sch, "drift_events": drift.get("drift_events", [])[-20:]}

        if tool_name == "run_validation":
            sch = self._req("GET", f"{base}/schema")
            enforced = sch.get("enforced", {})
            doc = arguments["document"]
            issues: list[str] = []
            for req_field in enforced.get("required_fields", []):
                if req_field not in doc or doc[req_field] is None:
                    issues.append(f"Missing required field '{req_field}'")
            field_types = enforced.get("field_types", {})
            for fp, expected_type in field_types.items():
                if fp in doc and doc[fp] is not None:
                    actual_t = _match_field_type(doc[fp])
                    if expected_type == "number" and actual_t in ("integer", "number"):
                        continue
                    if actual_t != expected_type:
                        issues.append(f"Field '{fp}' expected '{expected_type}', got '{actual_t}'")
            return {
                "valid": len(issues) == 0,
                "mode": enforced.get("mode", "off"),
                "issues": issues,
            }

        if tool_name == "preview_ingestion":
            docs = arguments["documents"][:20]
            normalized = []
            rejected = []
            for idx, item in enumerate(docs):
                if not isinstance(item, dict):
                    rejected.append({"row": idx + 1, "error": "Record must be JSON object"})
                    continue
                n_doc = normalize_document(item, coerce_strings=False)
                if not n_doc:
                    rejected.append({"row": idx + 1, "error": "Empty document"})
                else:
                    normalized.append(n_doc)
            return {
                "total_previewed": len(docs),
                "valid_count": len(normalized),
                "rejected_count": len(rejected),
                "sample_normalized": normalized[:5],
                "rejected": rejected[:10],
            }

        if tool_name == "execute_read_only_query":
            payload = {
                "operation": "find",
                "filter": arguments.get("filter", {}),
                "limit": min(int(arguments.get("limit", 20)), 50),
                "skip": 0,
            }
            if "projection" in arguments:
                payload["projection"] = arguments["projection"]
            if "sort" in arguments:
                payload["sort"] = arguments["sort"]
            return self._req("POST", f"{base}/query", payload)

        if tool_name == "explain_query":
            payload = {
                "operation": "explain",
                "filter": arguments.get("filter", {}),
                "limit": min(int(arguments.get("limit", 20)), 50),
            }
            if "sort" in arguments:
                payload["sort"] = arguments["sort"]
            return self._req("POST", f"{base}/query", payload)

        if tool_name == "recommend_index":
            sch = self._req("GET", f"{base}/schema")
            idxs = self._req("GET", f"{base}/indexes")
            recs = IndexRecommender.recommend(
                db,
                col,
                schema_info=sch,
                existing_indexes=list(idxs.get("indexes", [])),
                sample_queries=arguments.get("sample_queries"),
            )
            return {"recommendations": [r.to_dict() for r in recs]}

        if tool_name == "create_index":
            return self._req(
                "POST",
                f"{base}/indexes",
                {
                    "name": arguments["name"],
                    "field_path": arguments["field_path"],
                    "type": str(arguments["type"]).lower(),
                    "unique": bool(arguments.get("unique", False)),
                },
            )

        if tool_name == "update_schema_rules":
            return self._req("PUT", f"{base}/schema/rules", arguments["rules"])

        if tool_name == "insert_document":
            return self._req("POST", f"{base}/documents", arguments["document"])

        if tool_name == "delete_document":
            doc_id = str(arguments["doc_id"])
            return self._req("DELETE", f"{base}/documents/{_quote(doc_id)}")

        raise ToolPermissionError(f"Unsupported tool '{tool_name}'")
