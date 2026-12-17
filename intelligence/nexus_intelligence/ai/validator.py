"""Strict validator enforcing structured query contracts, permissions, and limits."""

from __future__ import annotations

import json
from typing import Any

from nexus_intelligence.ai.models import (
    READ_ONLY_OPERATIONS,
    SUPPORTED_FILTER_OPERATORS,
    WRITE_OPERATIONS,
    QuerySafetyLimits,
    StructuredQueryProposal,
    UserPermissions,
)


class ProposalValidationError(ValueError):
    """Raised when an LLM output violates JSON structure, permissions, or query limits."""


def _validate_filter_node(
    node: dict[str, Any],
    *,
    depth: int,
    limits: QuerySafetyLimits,
    term_counter: list[int],
) -> None:
    if depth > limits.max_filter_depth:
        raise ProposalValidationError(
            f"Filter nesting depth {depth} exceeds max {limits.max_filter_depth}"
        )

    for key, val in node.items():
        if not isinstance(key, str) or not key:
            raise ProposalValidationError("Filter key must be a non-empty string")

        term_counter[0] += 1
        if term_counter[0] > limits.max_filter_terms:
            raise ProposalValidationError(
                f"Filter term count exceeds maximum {limits.max_filter_terms}"
            )

        if key in ("$and", "$or"):
            if not isinstance(val, list) or not val:
                raise ProposalValidationError(f"Logical operator '{key}' requires a non-empty list")
            for sub in val:
                if not isinstance(sub, dict):
                    raise ProposalValidationError(
                        f"Logical operator '{key}' items must be JSON objects"
                    )
                _validate_filter_node(
                    sub, depth=depth + 1, limits=limits, term_counter=term_counter
                )
            continue

        if key.startswith("$"):
            raise ProposalValidationError(f"Unsupported top-level operator '{key}'")

        if isinstance(val, dict):
            if not val:
                raise ProposalValidationError(f"Empty operator object for field '{key}'")
            for op_key, op_val in val.items():
                if not isinstance(op_key, str) or op_key not in SUPPORTED_FILTER_OPERATORS:
                    raise ProposalValidationError(
                        f"Unsupported or disallowed filter operator '{op_key}'"
                    )
                if op_key == "$in" and (not isinstance(op_val, list) or not op_val):
                    raise ProposalValidationError("'$in' operator requires a non-empty list")
                if op_key == "$exists" and not isinstance(op_val, bool):
                    raise ProposalValidationError("'$exists' operator requires a boolean value")


class QueryProposalValidator:
    """Independently validates untrusted AI query proposals before engine execution."""

    @staticmethod
    def validate_raw_json(
        raw_text: str,
        *,
        known_collections: set[str],
        permissions: UserPermissions,
        limits: QuerySafetyLimits,
        write_confirmed: bool = False,
    ) -> StructuredQueryProposal:
        """Parse and strictly validate a raw LLM JSON query proposal."""
        cleaned = raw_text.strip()
        if cleaned.startswith("```"):
            lines = cleaned.splitlines()
            if len(lines) >= 2 and lines[0].startswith("```"):
                lines = lines[1:]
                if lines and lines[-1].strip() == "```":
                    lines = lines[:-1]
                cleaned = "\n".join(lines).strip()

        try:
            payload = json.loads(cleaned)
        except json.JSONDecodeError as exc:
            raise ProposalValidationError(f"Invalid JSON from AI provider: {exc.msg}") from exc

        if not isinstance(payload, dict):
            raise ProposalValidationError("Structured query output must be a JSON object")

        return QueryProposalValidator.validate_dict(
            payload,
            known_collections=known_collections,
            permissions=permissions,
            limits=limits,
            write_confirmed=write_confirmed,
        )

    @staticmethod
    def validate_dict(
        payload: dict[str, Any],
        *,
        known_collections: set[str],
        permissions: UserPermissions,
        limits: QuerySafetyLimits,
        write_confirmed: bool = False,
    ) -> StructuredQueryProposal:
        """Validate a parsed proposal dict against collections, permissions, and bounds."""
        collection = payload.get("collection")
        if not isinstance(collection, str) or not collection:
            raise ProposalValidationError("Proposal must specify non-empty string 'collection'")

        if (
            permissions.allowed_collections is not None
            and collection not in permissions.allowed_collections
        ):
            raise ProposalValidationError(
                f"Access to collection '{collection}' denied by user permissions"
            )

        if collection not in known_collections:
            raise ProposalValidationError(f"Hallucinated or nonexistent collection '{collection}'")

        operation = payload.get("operation", "find")
        if not isinstance(operation, str):
            raise ProposalValidationError("'operation' must be a string")
        op_lower = operation.lower()

        if op_lower in WRITE_OPERATIONS:
            if not permissions.allow_writes or not write_confirmed:
                raise ProposalValidationError(
                    f"Write operation '{op_lower}' blocked: read-only default enforced "
                    "unless explicitly authorized and confirmed"
                )
        elif op_lower not in READ_ONLY_OPERATIONS:
            raise ProposalValidationError(
                f"Unsupported operation '{operation}'; allowed: {sorted(READ_ONLY_OPERATIONS)}"
            )

        flt = payload.get("filter", {})
        if not isinstance(flt, dict):
            raise ProposalValidationError("'filter' must be a JSON object")
        term_counter = [0]
        _validate_filter_node(flt, depth=1, limits=limits, term_counter=term_counter)

        limit = payload.get("limit", 20)
        if isinstance(limit, bool) or not isinstance(limit, int):
            raise ProposalValidationError("'limit' must be an integer")
        if limit <= 0 or limit > limits.max_limit:
            raise ProposalValidationError(
                f"'limit' {limit} out of allowed bounds [1, {limits.max_limit}]"
            )

        skip = payload.get("skip", 0)
        if isinstance(skip, bool) or not isinstance(skip, int):
            raise ProposalValidationError("'skip' must be an integer")
        if skip < 0 or skip > limits.max_skip:
            raise ProposalValidationError(
                f"'skip' {skip} out of allowed bounds [0, {limits.max_skip}]"
            )

        projection = payload.get("projection", {})
        if not isinstance(projection, dict):
            raise ProposalValidationError("'projection' must be a JSON object")
        for k, v in projection.items():
            if not isinstance(k, str) or isinstance(v, bool) or v not in (0, 1):
                raise ProposalValidationError(
                    "Projection entries must map field names to integer 0 or 1"
                )

        sort = payload.get("sort", {})
        if not isinstance(sort, dict):
            raise ProposalValidationError("'sort' must be a JSON object")
        for k, v in sort.items():
            if not isinstance(k, str) or isinstance(v, bool) or v not in (-1, 1):
                raise ProposalValidationError("Sort entries must map field names to -1 or 1")

        reasoning = str(payload.get("reasoning_summary", ""))
        conf_raw = payload.get("confidence", 0.0)
        confidence = float(conf_raw) if isinstance(conf_raw, int | float) else 0.0

        return StructuredQueryProposal(
            collection=collection,
            operation=op_lower,
            filter=flt,
            projection=projection,
            sort=sort,
            limit=limit,
            skip=skip,
            is_write=(op_lower in WRITE_OPERATIONS),
            reasoning_summary=reasoning,
            confidence=max(0.0, min(1.0, confidence)),
        )
