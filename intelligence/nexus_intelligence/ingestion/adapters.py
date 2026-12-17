"""Streaming source adapters for CSV, JSON array, JSONL, and minimal REST feeds."""

from __future__ import annotations

import csv
import json
import urllib.request
from abc import ABC, abstractmethod
from collections.abc import Callable, Iterator
from pathlib import Path
from typing import Any

from nexus_intelligence.ingestion.models import SourceRecord, SourceType


def sanitize_headers(raw_headers: list[str]) -> list[str]:
    """Sanitize empty and duplicate CSV header names deterministically."""
    seen: dict[str, int] = {}
    cleaned: list[str] = []
    for idx, raw in enumerate(raw_headers, start=1):
        base = raw.strip() or f"col_{idx}"
        count = seen.get(base, 0) + 1
        seen[base] = count
        cleaned.append(base if count == 1 else f"{base}_{count}")
    return cleaned


class SourceAdapter(ABC):
    """Streaming interface yielding SourceRecord items with bounded memory."""

    source_type: SourceType
    source_name: str
    default_coerce_strings: bool = False

    @abstractmethod
    def stream(self) -> Iterator[SourceRecord]:
        """Yield records lazily one item at a time."""


class CsvAdapter(SourceAdapter):
    """Streaming CSV adapter supporting quoted commas, escaped quotes, and header cleanup."""

    source_type = SourceType.CSV
    default_coerce_strings = True

    def __init__(self, file_path: str | Path, *, encoding: str = "utf-8") -> None:
        self._path = Path(file_path)
        self.source_name = str(self._path)
        self._encoding = encoding

    def stream(self) -> Iterator[SourceRecord]:
        with self._path.open("r", encoding=self._encoding, newline="") as fh:
            reader = csv.reader(fh)
            try:
                raw_headers = next(reader)
            except StopIteration:
                return
            headers = sanitize_headers(raw_headers)
            for row_num, row in enumerate(reader, start=2):
                if not row:
                    continue
                if len(row) > len(headers):
                    yield SourceRecord(
                        row_number=row_num,
                        parse_error=(
                            f"CSV row has {len(row)} columns, expected at most {len(headers)}"
                        ),
                    )
                    continue
                doc: dict[str, Any] = {}
                for col_idx, header in enumerate(headers):
                    doc[header] = row[col_idx] if col_idx < len(row) else ""
                yield SourceRecord(row_number=row_num, document=doc)


class JsonlAdapter(SourceAdapter):
    """Streaming JSONL adapter reporting exact 1-based line numbers on malformed lines."""

    source_type = SourceType.JSONL
    default_coerce_strings = False

    def __init__(self, file_path: str | Path, *, encoding: str = "utf-8") -> None:
        self._path = Path(file_path)
        self.source_name = str(self._path)
        self._encoding = encoding

    def stream(self) -> Iterator[SourceRecord]:
        with self._path.open("r", encoding=self._encoding) as fh:
            for line_no, raw in enumerate(fh, start=1):
                stripped = raw.strip()
                if not stripped:
                    continue
                try:
                    parsed = json.loads(stripped)
                except json.JSONDecodeError as exc:
                    yield SourceRecord(
                        row_number=line_no,
                        parse_error=f"Malformed JSON at line {line_no}: {exc.msg}",
                    )
                    continue
                if not isinstance(parsed, dict):
                    yield SourceRecord(
                        row_number=line_no,
                        parse_error=f"JSONL line {line_no} must be a JSON object",
                    )
                    continue
                yield SourceRecord(row_number=line_no, document=parsed)


class JsonArrayAdapter(SourceAdapter):
    """Chunked streaming JSON array parser (`[{...}, ...]`) with bounded buffer usage.

    Note: Reads fixed-size text chunks and parses elements via `JSONDecoder.raw_decode`
    without calling `json.load()` on the whole file. Single array elements exceeding
    `max_element_bytes` are rejected cleanly.
    """

    source_type = SourceType.JSON_ARRAY
    default_coerce_strings = False

    def __init__(
        self,
        file_path: str | Path,
        *,
        encoding: str = "utf-8",
        chunk_size: int = 65536,
        max_element_bytes: int = 4 * 1024 * 1024,
    ) -> None:
        self._path = Path(file_path)
        self.source_name = str(self._path)
        self._encoding = encoding
        self._chunk_size = chunk_size
        self._max_element_bytes = max_element_bytes

    def stream(self) -> Iterator[SourceRecord]:
        decoder = json.JSONDecoder()
        with self._path.open("r", encoding=self._encoding) as fh:
            buf = ""
            eof = False
            pos = 0

            def ensure_data() -> None:
                nonlocal buf, eof, pos
                if pos > 0:
                    buf = buf[pos:]
                    pos = 0
                while not eof and len(buf) < self._chunk_size:
                    chunk = fh.read(self._chunk_size)
                    if not chunk:
                        eof = True
                    else:
                        buf += chunk

            def skip_ws() -> None:
                nonlocal pos
                while True:
                    while pos < len(buf) and buf[pos].isspace():
                        pos += 1
                    if pos < len(buf) or eof:
                        return
                    ensure_data()
                    if not buf:
                        return

            ensure_data()
            skip_ws()
            if pos >= len(buf) or buf[pos] != "[":
                yield SourceRecord(row_number=1, parse_error="JSON array must start with '['")
                return
            pos += 1

            item_num = 0
            while True:
                skip_ws()
                if pos >= len(buf):
                    yield SourceRecord(
                        row_number=item_num + 1,
                        parse_error="Unexpected EOF inside JSON array before ']'",
                    )
                    return
                if buf[pos] == "]":
                    return

                item_num += 1
                while True:
                    try:
                        obj, next_pos = decoder.raw_decode(buf, pos)
                        pos = next_pos
                        break
                    except json.JSONDecodeError as exc:
                        if eof or len(buf) - pos >= self._max_element_bytes:
                            yield SourceRecord(
                                row_number=item_num,
                                parse_error=f"Malformed JSON element {item_num}: {exc.msg}",
                            )
                            return
                        chunk = fh.read(self._chunk_size)
                        if not chunk:
                            eof = True
                        else:
                            buf += chunk

                if not isinstance(obj, dict):
                    yield SourceRecord(
                        row_number=item_num,
                        parse_error=f"Array item {item_num} must be a JSON object",
                    )
                else:
                    yield SourceRecord(row_number=item_num, document=obj)

                skip_ws()
                if pos < len(buf) and buf[pos] == ",":
                    pos += 1
                    continue
                if pos < len(buf) and buf[pos] == "]":
                    return
                yield SourceRecord(
                    row_number=item_num,
                    parse_error=f"Expected ',' or ']' after JSON array item {item_num}",
                )
                return


class RestSourceAdapter(SourceAdapter):
    """Minimal page-by-page REST/JSON feed adapter for bounded HTTP or mock fetchers."""

    source_type = SourceType.REST
    default_coerce_strings = False

    def __init__(
        self,
        endpoint_urls: list[str],
        *,
        fetcher: Callable[[str], list[dict[str, Any]]] | None = None,
        timeout_seconds: float = 10.0,
    ) -> None:
        self._urls = endpoint_urls
        self._fetcher = fetcher
        self._timeout = timeout_seconds
        self.source_name = endpoint_urls[0] if endpoint_urls else "rest://empty"

    def stream(self) -> Iterator[SourceRecord]:
        row_num = 0
        for url in self._urls:
            try:
                if self._fetcher is not None:
                    items = self._fetcher(url)
                else:
                    with urllib.request.urlopen(url, timeout=self._timeout) as resp:  # noqa: S310
                        payload = json.loads(resp.read().decode("utf-8"))
                    if not isinstance(payload, list):
                        row_num += 1
                        yield SourceRecord(
                            row_number=row_num,
                            parse_error=f"REST payload from {url} is not a JSON array",
                        )
                        continue
                    items = payload
            except Exception as exc:
                row_num += 1
                yield SourceRecord(row_number=row_num, parse_error=f"REST fetch failed: {exc}")
                continue

            for item in items:
                row_num += 1
                if not isinstance(item, dict):
                    yield SourceRecord(
                        row_number=row_num,
                        parse_error=f"REST item {row_num} must be a JSON object",
                    )
                else:
                    yield SourceRecord(row_number=row_num, document=item)
