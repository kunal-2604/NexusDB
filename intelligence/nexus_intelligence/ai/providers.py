"""Provider-neutral LLM interface and free open-source Groq API provider (Phase 10)."""

from __future__ import annotations

import http.client
import json
import os
import socket
import ssl
import time
import urllib.error
import urllib.parse
import urllib.request
from abc import ABC, abstractmethod
from dataclasses import dataclass
from pathlib import Path
from typing import Any

GROQ_CHAT_COMPLETIONS_URL = "https://api.groq.com/openai/v1/chat/completions"
GROQ_MODELS_URL = "https://api.groq.com/openai/v1/models"

GROQ_FREE_OPEN_SOURCE_MODELS: tuple[str, ...] = (
    "openai/gpt-oss-20b",
    "qwen/qwen3.8-27b",
    "openai/gpt-oss-120b",
    "allam-2-7b",
)


class ProviderError(RuntimeError):
    """Raised when an LLM provider encounters missing credentials, timeout, or HTTP errors."""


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
        timeout_seconds: float = 30.0,
    ) -> LLMResponse:
        """Generate a raw JSON string response constrained by `timeout_seconds`."""


def load_dotenv_into_env(*, search_paths: tuple[Path, ...] | None = None) -> None:
    """Load simple KEY=VALUE lines from `.env` files if not already set in `os.environ`.

    Reads runtime configuration cleanly using stdlib only and never logs secret values.
    """
    if search_paths is None:
        pkg_root = Path(__file__).resolve().parents[2]  # intelligence/
        repo_root = pkg_root.parent
        search_paths = (
            pkg_root / ".env",
            repo_root / ".env",
            Path.home() / ".nexusdb" / ".env",
            Path.cwd() / ".env",
        )

    for env_path in search_paths:
        if not env_path.is_file():
            continue
        try:
            content = env_path.read_text(encoding="utf-8")
        except OSError:
            continue
        for raw_line in content.splitlines():
            line = raw_line.strip()
            if not line or line.startswith("#") or "=" not in line:
                continue
            key, val = line.split("=", 1)
            key = key.strip()
            if key.startswith("export "):
                key = key[len("export ") :].strip()
            val = val.strip()
            if len(val) >= 2 and val[0] == val[-1] and val[0] in ("'", '"'):
                val = val[1:-1]
            if key and val and not os.environ.get(key):
                os.environ[key] = val


def _post_json_ipv4_fallback(
    url: str,
    body: bytes,
    headers: dict[str, str],
    timeout_seconds: float,
) -> dict[str, Any]:
    """Retry HTTPS POST forcing IPv4 resolution when OS dual-stack DNS fails."""
    parsed_url = urllib.parse.urlsplit(url)
    host = parsed_url.hostname or ""
    port = parsed_url.port or 443
    path = parsed_url.path or "/"
    if parsed_url.query:
        path = f"{path}?{parsed_url.query}"

    infos = socket.getaddrinfo(host, port, socket.AF_INET, socket.SOCK_STREAM)
    if not infos:
        raise OSError(f"No IPv4 address resolved for {host}")
    ipv4_addr = str(infos[0][4][0])

    ctx = ssl.create_default_context()
    conn = http.client.HTTPSConnection(ipv4_addr, port=port, timeout=timeout_seconds, context=ctx)
    try:
        # Preserve original SNI & Host header by wrapping socket with hostname match cleanly.
        sock = socket.create_connection((ipv4_addr, port), timeout=timeout_seconds)
        conn.sock = ctx.wrap_socket(sock, server_hostname=host)
        req_headers = {"Host": host, **headers}
        conn.request("POST", path, body=body, headers=req_headers)
        resp = conn.getresponse()
        raw = resp.read().decode("utf-8", errors="replace")
        if resp.status >= 400:
            raise ProviderError(f"Groq provider HTTP {resp.status}: {raw[:300] or resp.reason}")
        return dict(json.loads(raw))
    finally:
        conn.close()


def _post_json(
    url: str,
    payload: dict[str, Any],
    *,
    headers: dict[str, str],
    timeout_seconds: float,
) -> tuple[dict[str, Any], float]:
    """Execute a bounded HTTP JSON POST and return `(parsed_json, elapsed_ms)`."""
    merged_headers = {"User-Agent": "NexusDB-Intelligence/0.1", **headers}
    body = json.dumps(payload).encode("utf-8")
    req = urllib.request.Request(url, data=body, method="POST", headers=merged_headers)
    t0 = time.perf_counter()
    try:
        with urllib.request.urlopen(req, timeout=timeout_seconds) as resp:  # noqa: S310
            parsed = json.loads(resp.read().decode("utf-8"))
    except TimeoutError as exc:
        raise ProviderError("Groq provider request timed out") from exc
    except urllib.error.HTTPError as exc:
        try:
            err_detail = exc.read().decode("utf-8", errors="replace")[:300]
        except Exception:
            err_detail = ""
        raise ProviderError(f"Groq provider HTTP {exc.code}: {err_detail or exc.reason}") from exc
    except urllib.error.URLError as exc:
        if isinstance(exc.reason, socket.gaierror) or "getaddrinfo failed" in str(exc.reason):
            try:
                parsed = _post_json_ipv4_fallback(url, body, merged_headers, timeout_seconds)
                return parsed, (time.perf_counter() - t0) * 1000.0
            except ProviderError:
                raise
            except Exception:
                host = urllib.parse.urlsplit(url).hostname or "api.groq.com"
                raise ProviderError(
                    f"Cannot resolve '{host}' ({exc.reason}). "
                    "Check internet/DNS connectivity and ensure the gateway is not running "
                    "inside an offline sandbox."
                ) from exc
        raise ProviderError(f"Groq provider request failed: {exc.reason}") from exc
    except Exception as exc:
        raise ProviderError(f"Groq provider communication error: {exc}") from exc
    return parsed, (time.perf_counter() - t0) * 1000.0


class GroqProvider(LLMProvider):
    """Groq Cloud adapter serving free open-source LLMs (Llama 3.1/3.3, Qwen, etc.).

    Reads `GROQ_API_KEY` from `os.environ` or `intelligence/.env` at runtime and
    never logs or serializes credentials.
    """

    provider_name = "groq"

    def __init__(
        self,
        *,
        api_key_env: str = "GROQ_API_KEY",
        base_url: str = GROQ_CHAT_COMPLETIONS_URL,
        model_name: str | None = None,
    ) -> None:
        self._api_key_env = api_key_env
        self._base_url = base_url
        self.model_name = (
            model_name or os.environ.get("NEXUS_GROQ_MODEL") or GROQ_FREE_OPEN_SOURCE_MODELS[0]
        )

    def _resolve_api_key(self) -> str:
        load_dotenv_into_env()
        api_key = os.environ.get(self._api_key_env, "").strip()
        if not api_key:
            raise ProviderError(
                f"Missing Groq API key in environment or .env ('{self._api_key_env}')"
            )
        return api_key

    @staticmethod
    def list_available_models(
        *,
        api_key_env: str = "GROQ_API_KEY",
        timeout_seconds: float = 15.0,
    ) -> list[str]:
        """Fetch currently enabled model IDs from Groq API."""
        load_dotenv_into_env()
        api_key = os.environ.get(api_key_env, "").strip()
        if not api_key:
            raise ProviderError(f"Missing Groq API key in environment or .env ('{api_key_env}')")
        req = urllib.request.Request(
            GROQ_MODELS_URL,
            method="GET",
            headers={
                "User-Agent": "NexusDB-Intelligence/0.1",
                "Authorization": f"Bearer {api_key}",
            },
        )
        try:
            with urllib.request.urlopen(req, timeout=timeout_seconds) as resp:  # noqa: S310
                parsed = json.loads(resp.read().decode("utf-8"))
        except Exception as exc:
            raise ProviderError(f"Failed to query Groq models: {exc}") from exc
        return sorted(
            str(m["id"]) for m in parsed.get("data", []) if isinstance(m, dict) and "id" in m
        )

    def generate_structured(
        self,
        system_prompt: str,
        user_prompt: str,
        *,
        timeout_seconds: float = 30.0,
    ) -> LLMResponse:
        if timeout_seconds <= 0:
            raise ProviderError("Groq provider timeout exceeded (timeout <= 0)")

        api_key = self._resolve_api_key()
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
            headers={
                "Content-Type": "application/json",
                "Authorization": f"Bearer {api_key}",
            },
            timeout_seconds=timeout_seconds,
        )
        try:
            content = parsed["choices"][0]["message"]["content"]
        except (KeyError, IndexError, TypeError) as exc:
            raise ProviderError("Unexpected response shape from Groq API") from exc

        usage = parsed.get("usage", {})
        return LLMResponse(
            raw_text=str(content),
            model_name=str(parsed.get("model", self.model_name)),
            prompt_tokens=int(usage.get("prompt_tokens", 0)),
            completion_tokens=int(usage.get("completion_tokens", 0)),
            latency_ms=elapsed_ms,
        )
