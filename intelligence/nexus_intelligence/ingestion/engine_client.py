"""Subprocess bridge connecting the Python ingestion pipeline to `nexus_db`."""

from __future__ import annotations

import json
import os
import subprocess
import tempfile
from pathlib import Path
from typing import Any

from nexus_intelligence.ingestion.models import IdempotencyPolicy


def resolve_nexus_db_binary(explicit_path: str | Path | None = None) -> Path:
    """Locate the compiled `nexus_db` executable deterministically."""
    if explicit_path is not None:
        candidate = Path(explicit_path)
        if candidate.is_file():
            return candidate
        raise FileNotFoundError(f"nexus_db executable not found at {candidate}")

    env_path = os.environ.get("NEXUS_DB_BIN")
    if env_path:
        candidate = Path(env_path)
        if candidate.is_file():
            return candidate
        raise FileNotFoundError(f"NEXUS_DB_BIN points to missing binary: {candidate}")

    repo_root = Path(__file__).resolve().parents[3]
    names = ["nexus_db.exe", "nexus_db"]
    search_dirs = [
        repo_root / "build" / "database-engine",
        repo_root / "build" / "database-engine" / "Debug",
        repo_root / "build" / "database-engine" / "Release",
    ]
    for directory in search_dirs:
        for name in names:
            candidate = directory / name
            if candidate.is_file():
                return candidate

    raise FileNotFoundError(
        "Could not locate compiled nexus_db binary; build the C++ engine or set NEXUS_DB_BIN"
    )


class NexusEngineClient:
    """Bounded-batch client communicating with `nexus_db` over a persistent quiet REPL pipe."""

    def __init__(
        self,
        db_dir: str | Path,
        *,
        db_name: str = "nexus_db",
        engine_bin: str | Path | None = None,
    ) -> None:
        self._db_dir = Path(db_dir)
        self._db_name = db_name
        self._exe = resolve_nexus_db_binary(engine_bin)
        self._proc: subprocess.Popen[str] | None = None
        self._tmp_dir: tempfile.TemporaryDirectory[str] | None = None

    def __enter__(self) -> NexusEngineClient:
        return self

    def __exit__(self, exc_type: Any, exc: Any, tb: Any) -> None:
        self.close()

    def run_cli(self, *args: str) -> subprocess.CompletedProcess[str]:
        """Execute a one-shot `nexus_db` CLI command."""
        # Single-writer WAL allows one active process at a time; release worker if open.
        if self._proc is not None:
            self.close()
        cmd = [str(self._exe), "--db", str(self._db_dir), *args]
        return subprocess.run(
            cmd,
            capture_output=True,
            text=True,
            encoding="utf-8",
            check=False,
        )

    def ensure_initialized(self) -> None:
        """Initialize the database directory if `catalog.nxcat` does not yet exist."""
        if not (self._db_dir / "catalog.nxcat").exists():
            res = self.run_cli("init", self._db_name)
            if res.returncode != 0:
                raise RuntimeError(f"Failed to initialize database: {res.stderr.strip()}")

    def ensure_collection(self, collection: str) -> None:
        """Ensure the target collection exists before opening the persistent worker."""
        self.ensure_initialized()
        res = self.run_cli("create-collection", collection)
        if res.returncode != 0 and "COLLECTION_ALREADY_EXISTS" not in res.stderr:
            raise RuntimeError(f"Failed to ensure collection '{collection}': {res.stderr.strip()}")

    def open(self) -> None:
        """Start the persistent `--quiet repl` subprocess if not already running."""
        if self._proc is not None:
            return
        self.ensure_initialized()
        self._tmp_dir = tempfile.TemporaryDirectory(prefix="nexus_ingest_")
        self._proc = subprocess.Popen(
            [str(self._exe), "--db", str(self._db_dir), "--quiet", "repl", self._db_name],
            stdin=subprocess.PIPE,
            stdout=subprocess.PIPE,
            stderr=subprocess.PIPE,
            text=True,
            encoding="utf-8",
            bufsize=1,
        )

    def close(self) -> None:
        """Gracefully flush and shut down the persistent worker process."""
        if self._proc is not None:
            proc = self._proc
            self._proc = None
            try:
                if proc.stdin is not None and not proc.stdin.closed:
                    proc.stdin.write("exit\n")
                    proc.stdin.flush()
                    proc.stdin.close()
                proc.wait(timeout=30)
            except Exception:
                proc.kill()
                proc.wait(timeout=5)
        if self._tmp_dir is not None:
            self._tmp_dir.cleanup()
            self._tmp_dir = None

    def _send_jsonl_command(
        self,
        command_line: str,
        docs: list[dict[str, Any]],
    ) -> dict[str, Any]:
        self.open()
        assert self._proc is not None
        assert self._proc.stdin is not None
        assert self._proc.stdout is not None
        assert self._tmp_dir is not None

        batch_file = Path(self._tmp_dir.name) / "batch.jsonl"
        with batch_file.open("w", encoding="utf-8") as fh:
            for doc in docs:
                fh.write(json.dumps(doc, ensure_ascii=False))
                fh.write("\n")

        cmd = command_line.format(path=batch_file.as_posix())
        self._proc.stdin.write(cmd + "\n")
        self._proc.stdin.flush()

        response_line = self._proc.stdout.readline()
        if not response_line:
            stderr_out = self._proc.stderr.read() if self._proc.stderr else ""
            raise RuntimeError(f"nexus_db worker exited unexpectedly: {stderr_out.strip()}")

        parsed = json.loads(response_line)
        if isinstance(parsed, dict) and parsed.get("ok") is False:
            raise RuntimeError(
                f"Engine command '{cmd.split()[0]}' failed with code {parsed.get('exit_code')}"
            )
        return parsed

    def preview_ingest(self, collection: str, docs: list[dict[str, Any]]) -> dict[str, Any]:
        """Run non-mutating schema/validation/drift preview on a candidate sample."""
        self.ensure_collection(collection)
        return self._send_jsonl_command(f'preview-ingest {collection} "{{path}}"', docs)

    def batch_insert(
        self,
        collection: str,
        docs: list[dict[str, Any]],
        *,
        idempotency: IdempotencyPolicy = IdempotencyPolicy.SKIP_EXISTING,
    ) -> dict[str, Any]:
        """Insert a bounded batch atomically under WAL protection and return report JSON."""
        return self._send_jsonl_command(
            f'batch-insert {collection} "{{path}}" --idempotency {idempotency.value}',
            docs,
        )

    def inspect_schema(self, collection: str) -> dict[str, Any]:
        """Return observed schema JSON for `collection` via one-shot CLI."""
        res = self.run_cli("inspect-schema", collection)
        if res.returncode != 0:
            raise RuntimeError(f"inspect-schema failed: {res.stderr.strip()}")
        return json.loads(res.stdout)

    def set_schema_rules(self, collection: str, rules: dict[str, Any]) -> None:
        """Apply enforced schema rules cleanly on `collection`."""
        self.ensure_collection(collection)
        res = self.run_cli("set-schema-rules", collection, json.dumps(rules))
        if res.returncode != 0:
            raise RuntimeError(f"set-schema-rules failed: {res.stderr.strip()}")

    def scan_count(self, collection: str) -> int:
        """Return document count in `collection` from `check-consistency`."""
        res = self.run_cli("check-consistency", collection)
        if res.returncode != 0:
            raise RuntimeError(f"check-consistency failed: {res.stderr.strip()}")
        for line in res.stdout.splitlines():
            for token in line.split():
                if token.startswith("live_records="):
                    return int(token.split("=", 1)[1])
        raise RuntimeError(f"Could not parse live_records from check-consistency: {res.stdout}")
