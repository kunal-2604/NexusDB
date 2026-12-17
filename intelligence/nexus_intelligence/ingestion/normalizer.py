"""Conservative type normalization and deterministic idempotency helpers."""

from __future__ import annotations

import hashlib
import math
import re
from typing import Any

_INT_RE = re.compile(r"^-?(?:0|[1-9][0-9]*)$")
_FLOAT_RE = re.compile(r"^-?(?:0|[1-9][0-9]*)\.[0-9]+(?:[eE][+-]?[0-9]+)?$")
_EMPTY_SENTINEL = object()


def normalize_scalar_string(value: str) -> Any:
    """Apply conservative scalar normalization to CSV/untyped string values.

    Rules:
    - Empty/whitespace-only strings return `_EMPTY_SENTINEL` (omitted as missing optional field).
    - Leading-zero numbers such as `'00123'` stay strings so codes/ZIPs are never corrupted.
    - `'true'` / `'false'` (case-insensitive) map to Python `bool`.
    - `'null'` (lowercase) maps to `None` only if exact; mixed strings remain `str`.
    - Finite canonical integers and decimal/scientific floats convert to `int`/`float`.
    """
    stripped = value.strip()
    if stripped == "":
        return _EMPTY_SENTINEL

    lower = stripped.lower()
    if lower == "true":
        return True
    if lower == "false":
        return False
    if lower == "null":
        return None

    if _INT_RE.fullmatch(stripped):
        return int(stripped)

    if _FLOAT_RE.fullmatch(stripped):
        parsed = float(stripped)
        if math.isfinite(parsed):
            return parsed

    return stripped


def normalize_document(
    raw: dict[str, Any],
    *,
    coerce_strings: bool = True,
    idempotency_key: str | None = None,
    row_number: int | None = None,
) -> dict[str, Any]:
    """Normalize a candidate record dictionary deterministically.

    When `idempotency_key` and `row_number` are provided and `_id` is missing,
    a stable SHA-256 derived `_id` is assigned so job retries are duplicate-safe.
    """
    out: dict[str, Any] = {}
    for key, val in raw.items():
        if not key:
            continue
        if isinstance(val, str) and coerce_strings and key != "_id":
            converted = normalize_scalar_string(val)
            if converted is _EMPTY_SENTINEL:
                continue
            out[key] = converted
        elif isinstance(val, float) and not math.isfinite(val):
            raise ValueError(f"Non-finite float value in field '{key}'")
        else:
            out[key] = val

    if "_id" not in out and idempotency_key is not None and row_number is not None:
        digest = hashlib.sha256(f"{idempotency_key}:{row_number}".encode()).hexdigest()[:24]
        out["_id"] = f"ing_{digest}"

    return out
