"""CLI interface for NEXUS DB AI natural-language querying and schema analysis (Groq)."""

from __future__ import annotations

import argparse
import json
import sys
from pathlib import Path

from nexus_intelligence.ai.models import QuerySafetyLimits, UserPermissions
from nexus_intelligence.ai.providers import (
    GROQ_CHAT_COMPLETIONS_URL,
    GROQ_FREE_OPEN_SOURCE_MODELS,
    GroqProvider,
)
from nexus_intelligence.ai.service import AiIntelligenceService


def _add_groq_args(p: argparse.ArgumentParser) -> None:
    p.add_argument(
        "--model",
        default=GROQ_FREE_OPEN_SOURCE_MODELS[0],
        help=f"Free open-source Groq model (e.g. {', '.join(GROQ_FREE_OPEN_SOURCE_MODELS)})",
    )
    p.add_argument("--base-url", default=GROQ_CHAT_COMPLETIONS_URL, help="Groq endpoint override")
    p.add_argument("--api-key-env", default="GROQ_API_KEY", help="Env var holding Groq API key")
    p.add_argument("--timeout", type=float, default=30.0, help="Request timeout in seconds")


def _build_parser() -> argparse.ArgumentParser:
    parser = argparse.ArgumentParser(prog="nexus-ai", description="NEXUS DB AI Layer CLI (Groq)")
    sub = parser.add_subparsers(dest="command", required=True)

    p_ask = sub.add_parser("ask", help="Translate NL question to validated structured query")
    p_ask.add_argument("--db", required=True)
    p_ask.add_argument("--question", "-q", required=True)
    _add_groq_args(p_ask)
    p_ask.add_argument("--allow-collection", action="append", default=None)
    p_ask.add_argument("--max-limit", type=int, default=100)

    p_sch = sub.add_parser("explain-schema", help="Explain drift and propose mappings safely")
    p_sch.add_argument("--db", required=True)
    p_sch.add_argument("--collection", "-c", required=True)
    p_sch.add_argument("--offline", action="store_true", help="Run without calling Groq LLM")
    _add_groq_args(p_sch)

    p_mod = sub.add_parser("list-models", help="List available Groq models using configured key")
    p_mod.add_argument("--api-key-env", default="GROQ_API_KEY")

    return parser


def main(argv: list[str] | None = None) -> int:
    """Execute Phase 10 AI CLI commands using Groq free open-source models."""
    args = _build_parser().parse_args(argv)

    try:
        if args.command == "list-models":
            models = GroqProvider.list_available_models(api_key_env=args.api_key_env)
            print(json.dumps({"models": models}, indent=2))
            return 0

        use_offline = getattr(args, "offline", False)
        provider = (
            None
            if use_offline
            else GroqProvider(
                api_key_env=args.api_key_env,
                base_url=args.base_url,
                model_name=args.model,
            )
        )
        service = AiIntelligenceService(Path(args.db), provider=provider)

        if args.command == "ask":
            allowed = (
                frozenset(args.allow_collection) if args.allow_collection is not None else None
            )
            perms = UserPermissions(allowed_collections=allowed, allow_writes=False)
            limits = QuerySafetyLimits(max_limit=args.max_limit, timeout_seconds=args.timeout)
            res = service.ask(args.question, permissions=perms, limits=limits)
            print(json.dumps(res.to_dict(), indent=2))
            return 0

        if args.command == "explain-schema":
            rep = service.analyze_schema(args.collection, timeout_seconds=args.timeout)
            print(json.dumps(rep.to_dict(), indent=2))
            return 0
    except Exception as exc:
        print(f"ERROR: {exc}", file=sys.stderr)
        return 1

    return 1


if __name__ == "__main__":
    raise SystemExit(main())
