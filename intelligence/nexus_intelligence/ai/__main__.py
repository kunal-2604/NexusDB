"""CLI interface for NEXUS DB AI natural-language querying and schema analysis."""

from __future__ import annotations

import argparse
import json
import sys
from pathlib import Path

from nexus_intelligence.ai.models import QuerySafetyLimits, UserPermissions
from nexus_intelligence.ai.providers import (
    LLMProvider,
    MockLLMProvider,
    OllamaProvider,
    OpenAICompatibleProvider,
)
from nexus_intelligence.ai.service import AiIntelligenceService


def _add_provider_args(p: argparse.ArgumentParser, *, allow_none: bool = False) -> None:
    choices = ["mock", "ollama", "openai", "none"] if allow_none else ["mock", "ollama", "openai"]
    p.add_argument("--provider", choices=choices, default="mock")
    p.add_argument("--model", default=None, help="LLM model name (e.g. qwen2.5:7b, llama3.2)")
    p.add_argument("--base-url", default=None, help="Custom LLM API endpoint / Ollama host URL")
    p.add_argument("--api-key-env", default="OPENAI_API_KEY", help="Env var holding API key")
    p.add_argument("--timeout", type=float, default=60.0, help="Provider request timeout (seconds)")


def _build_provider(args: argparse.Namespace) -> LLMProvider | None:
    if args.provider == "mock":
        return MockLLMProvider(model_name=args.model or "nexus-mock-v1")
    if args.provider == "ollama":
        return OllamaProvider(base_url=args.base_url, model_name=args.model)
    if args.provider == "openai":
        return OpenAICompatibleProvider(
            api_key_env=args.api_key_env,
            base_url=args.base_url or "https://api.openai.com/v1/chat/completions",
            model_name=args.model or "gpt-4o-mini",
        )
    return None


def _build_parser() -> argparse.ArgumentParser:
    parser = argparse.ArgumentParser(prog="nexus-ai", description="NEXUS DB AI Layer CLI")
    sub = parser.add_subparsers(dest="command", required=True)

    p_ask = sub.add_parser("ask", help="Translate NL question to validated structured query")
    p_ask.add_argument("--db", required=True)
    p_ask.add_argument("--question", "-q", required=True)
    _add_provider_args(p_ask, allow_none=False)
    p_ask.add_argument("--allow-collection", action="append", default=None)
    p_ask.add_argument("--max-limit", type=int, default=100)

    p_sch = sub.add_parser("explain-schema", help="Explain drift and propose mappings safely")
    p_sch.add_argument("--db", required=True)
    p_sch.add_argument("--collection", "-c", required=True)
    _add_provider_args(p_sch, allow_none=True)

    return parser


def main(argv: list[str] | None = None) -> int:
    """Execute Phase 10 AI CLI commands."""
    args = _build_parser().parse_args(argv)
    provider = _build_provider(args)
    service = AiIntelligenceService(Path(args.db), provider=provider)
    try:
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
