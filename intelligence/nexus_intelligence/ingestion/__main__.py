"""CLI entry point for NEXUS DB autonomous data ingestion."""

from __future__ import annotations

import argparse
import json
import sys
from pathlib import Path

from nexus_intelligence.ingestion.manager import IngestionManager, create_file_adapter
from nexus_intelligence.ingestion.models import IdempotencyPolicy, SourceType


def _build_parser() -> argparse.ArgumentParser:
    parser = argparse.ArgumentParser(prog="nexus-ingest", description="NEXUS DB Ingestion CLI")
    sub = parser.add_subparsers(dest="command", required=True)

    def add_common_source(p: argparse.ArgumentParser) -> None:
        p.add_argument("--db", required=True, help="Database directory")
        p.add_argument("--collection", "-c", required=True, help="Target collection")
        p.add_argument("--source", "-s", required=True, help="Source file path (.csv/.jsonl/.json)")
        p.add_argument(
            "--format",
            choices=["csv", "jsonl", "json_array"],
            default=None,
            help="Explicit source format (auto-detected if omitted)",
        )

    p_prev = sub.add_parser("preview", help="Preview schema, validation, and drift without writes")
    add_common_source(p_prev)
    p_prev.add_argument("--sample-size", type=int, default=100)

    p_run = sub.add_parser("run", help="Run a bounded-batch streaming ingestion job")
    add_common_source(p_run)
    p_run.add_argument("--batch-size", type=int, default=500)
    p_run.add_argument("--job-id", default=None)
    p_run.add_argument(
        "--idempotency",
        choices=["skip", "fail"],
        default="skip",
        help="Duplicate _id policy",
    )
    p_run.add_argument("--idempotency-key", default=None, help="Key for deterministic _id retries")
    p_run.add_argument("--sample-size", type=int, default=100, help="Preview sample size")
    p_run.add_argument("--yes", action="store_true", help="Skip interactive preview approval")

    p_stat = sub.add_parser("status", help="Inspect persisted ingestion job status")
    p_stat.add_argument("--db", required=True)
    p_stat.add_argument("--job-id", required=True)

    p_list = sub.add_parser("list-jobs", help="List persisted ingestion jobs")
    p_list.add_argument("--db", required=True)

    p_rej = sub.add_parser("rejections", help="Print rejected rows for a job")
    p_rej.add_argument("--db", required=True)
    p_rej.add_argument("--job-id", required=True)
    p_rej.add_argument("--limit", type=int, default=50)

    return parser


def main(argv: list[str] | None = None) -> int:
    """Execute ingestion CLI commands."""
    args = _build_parser().parse_args(argv)

    if args.command == "status":
        mgr = IngestionManager(Path(args.db))
        print(json.dumps(mgr.get_job(args.job_id).to_dict(), indent=2))
        return 0

    if args.command == "list-jobs":
        mgr = IngestionManager(Path(args.db))
        print(json.dumps([j.to_dict() for j in mgr.list_jobs()], indent=2))
        return 0

    if args.command == "rejections":
        mgr = IngestionManager(Path(args.db))
        print(json.dumps(mgr.load_rejections(args.job_id, limit=args.limit), indent=2))
        return 0

    src_type = SourceType(args.format) if args.format else None
    adapter = create_file_adapter(args.source, source_type=src_type)
    mgr = IngestionManager(Path(args.db))

    if args.command == "preview":
        rep = mgr.preview(adapter, args.collection, sample_limit=args.sample_size)
        print(json.dumps(rep.to_dict(), indent=2))
        return 0

    if args.command == "run":
        if not args.yes:
            rep = mgr.preview(
                adapter,
                args.collection,
                sample_limit=args.sample_size,
                idempotency_key=args.idempotency_key,
            )
            print("=== Ingestion Preview ===", file=sys.stderr)
            print(json.dumps(rep.to_dict(), indent=2), file=sys.stderr)
            answer = input("Proceed with ingestion? [y/N]: ").strip().lower()
            if answer not in ("y", "yes"):
                print("Ingestion cancelled before writing.", file=sys.stderr)
                return 1

        job = mgr.run_job(
            adapter,
            args.collection,
            batch_size=args.batch_size,
            job_id=args.job_id,
            idempotency_policy=IdempotencyPolicy(args.idempotency),
            idempotency_key=args.idempotency_key,
        )
        print(json.dumps(job.to_dict(), indent=2))
        return 0

    return 1


if __name__ == "__main__":
    raise SystemExit(main())
