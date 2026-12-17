"""Provider-neutral LLM interfaces, deterministic MockLLMProvider, and optional REST adapter."""

from __future__ import annotations

import json
import os
import re
import time
import urllib.error
import urllib.request
from abc import ABC, abstractmethod
from collections.abc import Callable
from dataclasses import dataclass
from typing import Any


class ProviderError(RuntimeError):
    """Raised when an LLM provider encounters timeout, HTTP, or protocol failures."""


@dataclass(frozen=True, slots=True)
class LLMResponse:
    """Raw structured response and token telemetry from an LLM provider."""

    raw_text: str
    model_name: str
    prompt_tokens: int = 0
    completion_tokens: int = 0
    latency_ms: float = 0.0


class LLMProvider(ABC):
    """Provider-neutral interface for structured AI completion generation."""

    provider_name: str
    model_name: str

    @abstractmethod
    def generate_structured(
        self,
        system_prompt: str,
        user_prompt: str,
        *,
        timeout_seconds: float = 15.0,
    ) -> LLMResponse:
        """Generate a raw JSON string response constrained by `timeout_seconds`."""


class MockLLMProvider(LLMProvider):
    """Deterministic mock/offline provider for automated tests and offline demos.

    Supports either:
    - Scripted sequence of responses/exceptions (for testing invalid JSON, repairs, timeouts, etc.)
    - Deterministic NL-to-structured-query synthesis using only the provided schema context JSON.
    """

    provider_name = "mock"

    def __init__(
        self,
        *,
        model_name: str = "nexus-mock-v1",
        scripted_responses: list[str | Exception | Callable[[str, str], str]] | None = None,
    ) -> None:
        self.model_name = model_name
        self._scripted = list(scripted_responses) if scripted_responses is not None else None
        self.calls: list[dict[str, str]] = []

    def generate_structured(
        self,
        system_prompt: str,
        user_prompt: str,
        *,
        timeout_seconds: float = 15.0,
    ) -> LLMResponse:
        self.calls.append({"system": system_prompt, "user": user_prompt})
        if timeout_seconds <= 0:
            raise ProviderError("LLM provider timeout exceeded (timeout <= 0)")

        if self._scripted is not None:
            if not self._scripted:
                raise ProviderError("MockLLMProvider exhausted scripted responses")
            nxt = self._scripted.pop(0)
            if isinstance(nxt, Exception):
                raise nxt
            raw = nxt(system_prompt, user_prompt) if callable(nxt) else nxt
            return LLMResponse(
                raw_text=raw,
                model_name=self.model_name,
                prompt_tokens=max(1, len(user_prompt) // 4),
                completion_tokens=max(1, len(raw) // 4),
                latency_ms=1.0,
            )

        raw = self._synthesize_from_prompt(user_prompt)
        return LLMResponse(
            raw_text=raw,
            model_name=self.model_name,
            prompt_tokens=max(1, len(user_prompt) // 4),
            completion_tokens=max(1, len(raw) // 4),
            latency_ms=1.0,
        )

    @staticmethod
    def _extract_context_and_question(user_prompt: str) -> tuple[dict[str, Any], str]:
        ctx: dict[str, Any] = {}
        question = user_prompt
        ctx_match = re.search(
            r"<SCHEMA_CONTEXT>\s*(.*?)\s*</SCHEMA_CONTEXT>",
            user_prompt,
            re.DOTALL,
        )
        if ctx_match:
            try:
                ctx = json.loads(ctx_match.group(1))
            except json.JSONDecodeError:
                ctx = {}
        q_match = re.search(r"<USER_REQUEST>\s*(.*?)\s*</USER_REQUEST>", user_prompt, re.DOTALL)
        if q_match:
            question = q_match.group(1).strip()
        return ctx, question

    def _synthesize_from_prompt(self, user_prompt: str) -> str:
        ctx, question = self._extract_context_and_question(user_prompt)
        q_lower = question.lower()

        if "schema_mapping_task" in ctx:
            return self._synthesize_schema_mappings(ctx)

        collections = list(ctx.get("collections", {}).keys())
        target_col = collections[0] if collections else "default"
        for col in collections:
            if re.search(rf"\b{re.escape(col.lower())}\b", q_lower):
                target_col = col
                break

        col_info = ctx.get("collections", {}).get(target_col, {})
        fields = set(col_info.get("fields", {}).keys())

        if any(word in q_lower for word in ("delete ", "drop ", "remove ", "insert ", "update ")):
            return json.dumps(
                {
                    "collection": target_col,
                    "operation": "delete" if "delete" in q_lower else "update",
                    "filter": {},
                    "limit": 10,
                    "skip": 0,
                    "reasoning_summary": "Write intent detected in user prompt",
                    "confidence": 0.75,
                }
            )

        operation = "explain" if "explain" in q_lower else "find"
        flt: dict[str, Any] = {}
        # Extract simple comparisons like `age >= 25`, `score > 10`, `city == Pune`, `city = "Pune"`
        for match in re.finditer(
            r"\b([A-Za-z_][A-Za-z0-9_.]*)\s*(>=|<=|!=|==|=|>|<)\s*\"?([A-Za-z0-9_@.-]+)\"?",
            question,
        ):
            fld, op_str, val_raw = match.group(1), match.group(2), match.group(3)
            if fields and fld not in fields:
                continue
            val: Any = val_raw
            if re.fullmatch(r"-?[0-9]+", val_raw):
                val = int(val_raw)
            elif re.fullmatch(r"-?[0-9]+\.[0-9]+", val_raw):
                val = float(val_raw)
            op_map = {
                ">=": "$gte",
                "<=": "$lte",
                ">": "$gt",
                "<": "$lt",
                "!=": "$ne",
                "=": "$eq",
                "==": "$eq",
            }
            mapped = op_map[op_str]
            flt[fld] = val if mapped == "$eq" else {mapped: val}

        # Extract `"in <field> <value>"` or `"from <city>"` if field `city` exists
        if "city" in fields and "city" not in flt:
            city_m = re.search(r"\bin\s+([A-Z][a-zA-Z]+)\b", question)
            if city_m:
                flt["city"] = city_m.group(1)

        limit = 20
        lim_m = re.search(r"\b(?:top|limit)\s+([0-9]+)\b", q_lower)
        if lim_m:
            limit = int(lim_m.group(1))

        return json.dumps(
            {
                "collection": target_col,
                "operation": operation,
                "filter": flt,
                "limit": limit,
                "skip": 0,
                "reasoning_summary": f"Parsed {operation} query against '{target_col}'",
                "confidence": 0.9,
            }
        )

    @staticmethod
    def _synthesize_schema_mappings(ctx: dict[str, Any]) -> str:
        fields = list(ctx.get("fields", {}).keys())
        canonical_pairs = {
            "cust_nm": "customer_name",
            "cust_id": "customer_id",
            "usr_email": "email",
            "ph_no": "phone_number",
            "addr": "address",
        }
        proposals = []
        for fld in fields:
            if fld in canonical_pairs:
                proposals.append(
                    {
                        "source_field": fld,
                        "target_field": canonical_pairs[fld],
                        "confidence": 0.85,
                        "reasoning": (
                            f"Abbreviation '{fld}' matches canonical '{canonical_pairs[fld]}'"
                        ),
                        "evidence_refs": [f"observed.fields.{fld}"],
                    }
                )
        return json.dumps({"mapping_proposals": proposals})


def _post_json(
    url: str,
    payload: dict[str, Any],
    *,
    headers: dict[str, str],
    timeout_seconds: float,
) -> tuple[dict[str, Any], float]:
    """Execute a bounded HTTP JSON POST and return `(parsed_json, elapsed_ms)`."""
    body = json.dumps(payload).encode("utf-8")
    req = urllib.request.Request(url, data=body, method="POST", headers=headers)
    t0 = time.perf_counter()
    try:
        with urllib.request.urlopen(req, timeout=timeout_seconds) as resp:  # noqa: S310
            parsed = json.loads(resp.read().decode("utf-8"))
    except TimeoutError as exc:
        raise ProviderError("LLM provider request timed out") from exc
    except urllib.error.URLError as exc:
        raise ProviderError(f"LLM provider request failed: {exc.reason}") from exc
    except Exception as exc:
        raise ProviderError(f"LLM provider communication error: {exc}") from exc
    return parsed, (time.perf_counter() - t0) * 1000.0


class OpenAICompatibleProvider(LLMProvider):
    """Optional real OpenAI-compatible HTTP chat-completions adapter using runtime env keys.

    Works with OpenAI, Groq, OpenRouter, LM Studio, or vLLM.
    API keys are read strictly from environment variables and never logged or serialized.
    """

    provider_name = "openai_compatible"

    def __init__(
        self,
        *,
        api_key_env: str = "OPENAI_API_KEY",
        base_url: str = "https://api.openai.com/v1/chat/completions",
        model_name: str = "gpt-4o-mini",
        require_api_key: bool = True,
    ) -> None:
        self._api_key_env = api_key_env
        self._base_url = base_url
        self.model_name = model_name
        self._require_api_key = require_api_key

    def generate_structured(
        self,
        system_prompt: str,
        user_prompt: str,
        *,
        timeout_seconds: float = 30.0,
    ) -> LLMResponse:
        api_key = os.environ.get(self._api_key_env, "").strip()
        if self._require_api_key and not api_key:
            raise ProviderError(
                f"Missing API credentials in environment variable '{self._api_key_env}'"
            )

        headers: dict[str, str] = {"Content-Type": "application/json"}
        if api_key:
            headers["Authorization"] = f"Bearer {api_key}"

        payload = {
            "model": self.model_name,
            "temperature": 0.0,
            "response_format": {"type": "json_object"},
            "messages": [
                {"role": "system", "content": system_prompt},
                {"role": "user", "content": user_prompt},
            ],
        }
        parsed, elapsed_ms = _post_json(
            self._base_url,
            payload,
            headers=headers,
            timeout_seconds=timeout_seconds,
        )
        try:
            content = parsed["choices"][0]["message"]["content"]
        except (KeyError, IndexError, TypeError) as exc:
            raise ProviderError("Unexpected response shape from LLM provider") from exc

        usage = parsed.get("usage", {})
        return LLMResponse(
            raw_text=str(content),
            model_name=str(parsed.get("model", self.model_name)),
            prompt_tokens=int(usage.get("prompt_tokens", 0)),
            completion_tokens=int(usage.get("completion_tokens", 0)),
            latency_ms=elapsed_ms,
        )


class OllamaProvider(LLMProvider):
    """First-class local open-source LLM adapter talking to an Ollama daemon (free/offline).

    Supports native Ollama `/api/chat` (`format="json"`) as well as OpenAI-compatible
    `/v1/chat/completions` URLs when explicitly configured via `base_url`.
    """

    provider_name = "ollama"

    def __init__(
        self,
        *,
        base_url: str | None = None,
        model_name: str | None = None,
    ) -> None:
        raw_url = base_url or os.environ.get("OLLAMA_HOST") or "http://localhost:11434"
        if not raw_url.startswith(("http://", "https://")):
            raw_url = f"http://{raw_url}"
        self._base_url = raw_url.rstrip("/")
        self.model_name = model_name or os.environ.get("NEXUS_OLLAMA_MODEL") or "qwen2.5:3b"

    def generate_structured(
        self,
        system_prompt: str,
        user_prompt: str,
        *,
        timeout_seconds: float = 60.0,
    ) -> LLMResponse:
        if self._base_url.endswith("/v1/chat/completions"):
            delegate = OpenAICompatibleProvider(
                api_key_env="OLLAMA_API_KEY",
                base_url=self._base_url,
                model_name=self.model_name,
                require_api_key=False,
            )
            return delegate.generate_structured(
                system_prompt, user_prompt, timeout_seconds=timeout_seconds
            )

        endpoint = (
            self._base_url if self._base_url.endswith("/api/chat") else f"{self._base_url}/api/chat"
        )
        payload = {
            "model": self.model_name,
            "stream": False,
            "format": "json",
            "options": {"temperature": 0.0},
            "messages": [
                {"role": "system", "content": system_prompt},
                {"role": "user", "content": user_prompt},
            ],
        }
        parsed, elapsed_ms = _post_json(
            endpoint,
            payload,
            headers={"Content-Type": "application/json"},
            timeout_seconds=timeout_seconds,
        )
        try:
            content = parsed["message"]["content"]
        except (KeyError, TypeError) as exc:
            raise ProviderError("Unexpected response shape from Ollama /api/chat") from exc

        return LLMResponse(
            raw_text=str(content),
            model_name=str(parsed.get("model", self.model_name)),
            prompt_tokens=int(parsed.get("prompt_eval_count", 0)),
            completion_tokens=int(parsed.get("eval_count", 0)),
            latency_ms=elapsed_ms,
        )
