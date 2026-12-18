"""CLI entrypoint for launching the unified NexusDB API & Intelligence Gateway."""

from __future__ import annotations

import argparse
import signal
import sys
import time
from pathlib import Path

from nexus_intelligence.ai.providers import GROQ_FREE_OPEN_SOURCE_MODELS, GroqProvider
from nexus_intelligence.server.gateway import NexusApiGateway


def _build_parser() -> argparse.ArgumentParser:
    parser = argparse.ArgumentParser(prog="nexus-gateway", description="NexusDB HTTP API Gateway")
    parser.add_argument("--engine-url", default="http://127.0.0.1:8080")
    parser.add_argument("--jobs-dir", required=True, help="Directory for persisted job reports")
    parser.add_argument("--semantic-dir", default="", help="Directory for semantic vector indexes")
    parser.add_argument(
        "--dashboard-dir",
        default="",
        help="Optional static React/TypeScript build directory (dashboard/dist)",
    )
    parser.add_argument("--host", default="127.0.0.1")
    parser.add_argument("--port", type=int, default=8000)
    parser.add_argument("--max-request-bytes", type=int, default=4 * 1024 * 1024)
    parser.add_argument("--cors-origin", default="")
    parser.add_argument("--ai-model", default=GROQ_FREE_OPEN_SOURCE_MODELS[0])
    return parser


def main(argv: list[str] | None = None) -> int:
    """Run unified NexusDB API gateway until SIGINT/SIGTERM."""
    args = _build_parser().parse_args(argv)
    gw = NexusApiGateway(
        engine_url=args.engine_url,
        jobs_dir=Path(args.jobs_dir),
        semantic_dir=Path(args.semantic_dir) if args.semantic_dir else None,
        dashboard_dir=Path(args.dashboard_dir) if args.dashboard_dir else None,
        host=args.host,
        port=args.port,
        max_request_bytes=args.max_request_bytes,
        cors_origin=args.cors_origin,
        ai_provider=GroqProvider(model_name=args.ai_model),
    )
    gw.start()
    print(f"NexusDB Gateway listening on http://{args.host}:{gw.bound_port}", flush=True)

    stop = False

    def handle_sig(*_args: object) -> None:
        nonlocal stop
        stop = True

    signal.signal(signal.SIGINT, handle_sig)
    signal.signal(signal.SIGTERM, handle_sig)

    try:
        while not stop:
            time.sleep(0.1)
    finally:
        gw.stop()
    return 0


if __name__ == "__main__":
    sys.exit(main())
