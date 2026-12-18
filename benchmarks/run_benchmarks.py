"""Reproducible NexusDB Phase 12 benchmark suite (C++ engine + ingestion + semantic)."""

from __future__ import annotations

import argparse
import json
import os
import platform
import shutil
import subprocess
import tempfile
import time
import tracemalloc
from datetime import UTC, datetime
from pathlib import Path
from typing import Any

from nexus_intelligence.ingestion.adapters import JsonlAdapter
from nexus_intelligence.ingestion.manager import IngestionManager
from nexus_intelligence.ingestion.models import IdempotencyPolicy
from nexus_intelligence.semantic.providers import LocalHashEmbeddingProvider
from nexus_intelligence.semantic.service import SemanticSearchService
from nexus_intelligence.semantic.store import SemanticIndexStore


class _InMemoryDictAdapter:
    """Authoritative in-memory adapter measuring pure semantic vector scan + fetch latency."""

    def __init__(self, docs: list[dict[str, Any]]) -> None:
        self._by_id = {str(d["_id"]): d for d in docs}

    def list_documents(
        self, database: str, collection: str, *, limit: int = 1000, skip: int = 0
    ) -> list[dict[str, Any]]:
        vals = list(self._by_id.values())
        return vals[skip : skip + limit]

    def get_document(
        self, database: str, collection: str, doc_id: str
    ) -> dict[str, Any] | None:
        return self._by_id.get(doc_id)


def _detect_ram_gib() -> float | None:
    try:
        if os.name == "nt":
            import ctypes

            class MEMORYSTATUSEX(ctypes.Structure):
                _fields_ = [
                    ("dwLength", ctypes.c_ulong),
                    ("dwMemoryLoad", ctypes.c_ulong),
                    ("ullTotalPhys", ctypes.c_ulonglong),
                    ("ullAvailPhys", ctypes.c_ulonglong),
                    ("ullTotalPageFile", ctypes.c_ulonglong),
                    ("ullAvailPageFile", ctypes.c_ulonglong),
                    ("ullTotalVirtual", ctypes.c_ulonglong),
                    ("ullAvailVirtual", ctypes.c_ulonglong),
                    ("ullAvailExtendedVirtual", ctypes.c_ulonglong),
                ]

            stat = MEMORYSTATUSEX()
            stat.dwLength = ctypes.sizeof(MEMORYSTATUSEX)
            if ctypes.windll.kernel32.GlobalMemoryStatusEx(ctypes.byref(stat)):  # type: ignore[attr-defined]
                return round(stat.ullTotalPhys / (1024.0**3), 2)
    except Exception:
        return None
    return None


def _run_ingestion_benchmark(
    nexus_db_exe: Path, work_dir: Path, count: int
) -> dict[str, Any]:
    db_dir = work_dir / "ingest_bench_db"
    jsonl_path = work_dir / "ingest_dataset.jsonl"

    subprocess.run(
        [str(nexus_db_exe), "--db", str(db_dir), "init", "ingestdb"],
        check=True,
        capture_output=True,
        text=True,
    )
    subprocess.run(
        [str(nexus_db_exe), "--db", str(db_dir), "create-collection", "events"],
        check=True,
        capture_output=True,
        text=True,
    )

    with jsonl_path.open("w", encoding="utf-8") as fh:
        for i in range(count):
            fh.write(
                json.dumps(
                    {
                        "_id": f"ing_{i}",
                        "service": f"svc_{i % 8}",
                        "latency_ms": float((i * 13) % 400),
                        "ok": (i % 10 != 0),
                    }
                )
                + "\n"
            )

    mgr = IngestionManager(
        db_dir,
        db_name="ingestdb",
        engine_bin=nexus_db_exe,
    )
    tracemalloc.start()
    t0 = time.perf_counter()
    job = mgr.run_job(
        JsonlAdapter(jsonl_path),
        "events",
        batch_size=min(250, max(50, count // 4)),
        idempotency_policy=IdempotencyPolicy.SKIP_EXISTING,
    )
    elapsed_ms = (time.perf_counter() - t0) * 1000.0
    _, peak_bytes = tracemalloc.get_traced_memory()
    tracemalloc.stop()

    return {
        "documents": job.accepted_count,
        "batch_size": job.batch_size,
        "batches": job.batch_count,
        "elapsed_ms": round(elapsed_ms, 2),
        "docs_per_sec": round(
            (job.accepted_count * 1000.0 / elapsed_ms) if elapsed_ms else 0.0, 2
        ),
        "peak_python_mib": round(peak_bytes / (1024.0 * 1024.0), 4),
    }


def _run_semantic_benchmark(work_dir: Path, count: int, reps: int) -> dict[str, Any]:
    docs = [
        {
            "_id": f"sem_{i}",
            "title": f"Distributed storage engine note {i}",
            "body": (
                "Write ahead log crash recovery B+ tree slotted page buffer pool indexing"
                if i % 3 == 0
                else f"Telemetry stream partition {i % 12} compaction metrics"
            ),
            "tier": "core" if i % 2 == 0 else "edge",
        }
        for i in range(count)
    ]
    provider = LocalHashEmbeddingProvider(dimension=128)
    adapter = _InMemoryDictAdapter(docs)
    svc = SemanticSearchService(SemanticIndexStore(work_dir / "semantic_store"))

    t_idx0 = time.perf_counter()
    svc.index_collection(adapter, "benchdb", "docs", provider)
    index_ms = (time.perf_counter() - t_idx0) * 1000.0

    latencies: list[float] = []
    for _ in range(reps):
        res = svc.search(
            adapter,
            "benchdb",
            "docs",
            "crash recovery slotted page buffer pool",
            provider,
            top_k=5,
            metadata_filter={"tier": "core"},
        )
        latencies.append(res.latency_ms)

    avg_ms = sum(latencies) / len(latencies)
    return {
        "documents": count,
        "dimension": provider.dimension,
        "index_build_ms": round(index_ms, 2),
        "repetitions": reps,
        "hybrid_search_avg_ms": round(avg_ms, 3),
        "hybrid_search_max_ms": round(max(latencies), 3),
    }


def _to_markdown(report: dict[str, Any]) -> str:
    env = report["environment"]
    cpp = report["cpp_engine"]["workloads"]
    ing = report["python_ingestion"]
    sem = report["semantic_search"]
    lines = [
        "# NexusDB Benchmark Report",
        "",
        f"- **Generated (UTC):** `{report['generated_at_utc']}`",
        f"- **OS / Python:** `{env['platform']}` / Python `{env['python_version']}`",
        f"- **CPU / RAM:** `{env['cpu_count']} logical cores` / `{env['ram_gib']} GiB`",
        (
            f"- **C++ Build:** `{env['cpp_build_type']}` "
            f"(`{env['cpp_compiler_id']}`, NexusDB `{env['nexus_version']}`)"
        ),
        f"- **Dataset Size:** `{report['parameters']['cpp_count']}` docs/collection (`reps={report['parameters']['reps']}`)",
        f"- **Cache Assumption:** `{report['cpp_engine']['methodology']['cache_assumption']}`",
        "",
        "| Workload | Result | Throughput / Speedup |",
        "|---|---|---|",
        f"| Batched WAL Insert | {cpp['insert_batched']['documents']} docs in {cpp['insert_batched']['total_ms']:.2f} ms | {cpp['insert_batched']['docs_per_sec']:.1f} docs/s |",
        f"| ID Lookup (warm) | avg {cpp['id_lookup']['avg_ms']:.4f} ms (p95 {cpp['id_lookup']['p95_ms']:.4f} ms) | {cpp['id_lookup']['samples']} samples |",
        f"| Collection Scan (`scan_all`) | avg {cpp['collection_scan_all']['avg_ms']:.2f} ms | {cpp['collection_scan_all']['docs_per_sec']:.1f} docs/s |",
        f"| Equality Query: Scan vs Hash Index | scan {cpp['equality_lookup_scan_vs_hash']['scan_avg_ms']:.3f} ms vs index {cpp['equality_lookup_scan_vs_hash']['hash_index_avg_ms']:.3f} ms | **{cpp['equality_lookup_scan_vs_hash']['speedup_x']:.2f}x** faster |",
        f"| Range Query: Scan vs B+ Tree Index | scan {cpp['range_query_scan_vs_btree']['scan_avg_ms']:.3f} ms vs btree {cpp['range_query_scan_vs_btree']['btree_index_avg_ms']:.3f} ms | **{cpp['range_query_scan_vs_btree']['speedup_x']:.2f}x** faster |",
        f"| Update (`$set`) | {cpp['update']['documents']} docs in {cpp['update']['total_ms']:.2f} ms | {cpp['update']['docs_per_sec']:.1f} docs/s |",
        f"| Delete (`delete_by_id`) | {cpp['delete']['documents']} docs in {cpp['delete']['total_ms']:.2f} ms | {cpp['delete']['docs_per_sec']:.1f} docs/s |",
        f"| DB Reopen / WAL Recovery | avg {cpp['restart_recovery']['avg_ms']:.2f} ms | p95 {cpp['restart_recovery']['p95_ms']:.2f} ms |",
        f"| Streaming Ingestion (Python + WAL) | {ing['documents']} docs in {ing['elapsed_ms']:.2f} ms | {ing['docs_per_sec']:.1f} docs/s (peak {ing['peak_python_mib']} MiB) |",
        f"| Hybrid Semantic Search (128d exact cosine + filter) | avg {sem['hybrid_search_avg_ms']:.3f} ms over {sem['documents']} vectors | index build {sem['index_build_ms']:.2f} ms |",
    ]
    return "\n".join(lines) + "\n"


def main(argv: list[str] | None = None) -> int:
    parser = argparse.ArgumentParser(
        description="Run reproducible NexusDB Phase 12 benchmarks."
    )
    parser.add_argument(
        "--build-dir",
        default="build",
        help="Path to CMake build output containing nexus_bench and nexus_db",
    )
    parser.add_argument("--cpp-count", type=int, default=2000)
    parser.add_argument("--ingestion-count", type=int, default=500)
    parser.add_argument("--semantic-count", type=int, default=500)
    parser.add_argument("--reps", type=int, default=3)
    parser.add_argument(
        "--out-dir", required=True, help="Directory to write JSON & Markdown reports"
    )
    args = parser.parse_args(argv)

    build_dir = Path(args.build_dir).resolve()
    ext = ".exe" if os.name == "nt" else ""
    nexus_bench = build_dir / "database-engine" / f"nexus_bench{ext}"
    nexus_db = build_dir / "database-engine" / f"nexus_db{ext}"
    if not nexus_bench.is_file() or not nexus_db.is_file():
        raise FileNotFoundError(
            f"Expected compiled binaries at {nexus_bench} and {nexus_db}; build project first."
        )

    out_dir = Path(args.out_dir).resolve()
    out_dir.mkdir(parents=True, exist_ok=True)
    work_dir = Path(tempfile.mkdtemp(prefix="nexus_bench_"))
    try:
        cpp_proc = subprocess.run(
            [
                str(nexus_bench),
                "--work-dir",
                str(work_dir / "cpp"),
                "--count",
                str(args.cpp_count),
                "--reps",
                str(args.reps),
            ],
            check=True,
            capture_output=True,
            text=True,
        )
        cpp_json = json.loads(cpp_proc.stdout)
        ing_json = _run_ingestion_benchmark(nexus_db, work_dir, args.ingestion_count)
        sem_json = _run_semantic_benchmark(work_dir, args.semantic_count, args.reps)
    finally:
        shutil.rmtree(work_dir, ignore_errors=True)

    report = {
        "generated_at_utc": datetime.now(UTC).strftime("%Y-%m-%dT%H:%M:%SZ"),
        "environment": {
            "platform": platform.platform(),
            "python_version": platform.python_version(),
            "cpu_count": os.cpu_count(),
            "processor": platform.processor(),
            "ram_gib": _detect_ram_gib(),
            "cpp_build_type": cpp_json["environment"]["build_type"],
            "cpp_compiler_id": cpp_json["environment"]["compiler_id"],
            "nexus_version": cpp_json["environment"]["nexus_version"],
        },
        "parameters": {
            "cpp_count": args.cpp_count,
            "ingestion_count": args.ingestion_count,
            "semantic_count": args.semantic_count,
            "reps": args.reps,
        },
        "cpp_engine": cpp_json,
        "python_ingestion": ing_json,
        "semantic_search": sem_json,
    }

    json_path = out_dir / "benchmark_report.json"
    md_path = out_dir / "benchmark_report.md"
    json_path.write_text(json.dumps(report, indent=2), encoding="utf-8")
    md_path.write_text(_to_markdown(report), encoding="utf-8")
    print(f"Wrote {json_path} and {md_path}")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
