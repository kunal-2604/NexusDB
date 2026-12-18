"""Embedding providers for NexusDB semantic search (stdlib-only + optional HTTP)."""

from __future__ import annotations

import hashlib
import json
import math
import os
import re
import urllib.error
import urllib.request
from abc import ABC, abstractmethod
from typing import Any

from nexus_intelligence.ai.providers import load_dotenv_into_env
from nexus_intelligence.semantic.models import DimensionMismatchError, ProviderUnavailableError

_TOKEN_RE = re.compile(r"[a-z0-9]+")


class EmbeddingProvider(ABC):
    """Provider-neutral interface producing fixed-dimension dense float vectors."""

    provider_name: str
    model_id: str
    model_version: str
    dimension: int

    @abstractmethod
    def embed_texts(self, texts: list[str]) -> list[list[float]]:
        """Embed `texts` into unit or fixed-dimension float vectors of length `self.dimension`."""


def _l2_normalize(vec: list[float]) -> list[float]:
    norm_sq = sum(x * x for x in vec)
    if norm_sq <= 1e-12:
        return vec
    inv = 1.0 / math.sqrt(norm_sq)
    return [x * inv for x in vec]


class LocalHashEmbeddingProvider(EmbeddingProvider):
    """Deterministic zero-dependency local feature-hashing embedding provider.

    Uses signed n-gram + token hashing into a configurable vector dimension so semantic
    similarity works reproducibly offline with zero external model weights or API keys.
    """

    provider_name = "local_hash"

    def __init__(
        self,
        *,
        model_id: str = "nexus-local-hash",
        model_version: str = "v1",
        dimension: int = 128,
    ) -> None:
        if dimension <= 0:
            raise ValueError("Embedding dimension must be positive")
        self.model_id = model_id
        self.model_version = model_version
        self.dimension = dimension

    def embed_texts(self, texts: list[str]) -> list[list[float]]:
        out: list[list[float]] = []
        dim = self.dimension
        salt = f"{self.model_id}:{self.model_version}".encode()
        for text in texts:
            vec = [0.0] * dim
            tokens = _TOKEN_RE.findall(text.lower())
            features: list[tuple[str, float]] = []
            for tok in tokens:
                features.append((f"w:{tok}", 1.5))
                if len(tok) >= 3:
                    for i in range(len(tok) - 2):
                        features.append((f"c3:{tok[i : i + 3]}", 0.6))
            for i in range(len(tokens) - 1):
                features.append((f"bg:{tokens[i]}_{tokens[i + 1]}", 1.2))
            for feat, weight in features:
                digest = hashlib.blake2b(salt + b"|" + feat.encode("utf-8"), digest_size=8).digest()
                bucket = int.from_bytes(digest[:4], "little") % dim
                sign = 1.0 if (digest[4] & 1) == 0 else -1.0
                vec[bucket] += sign * weight
            out.append(_l2_normalize(vec))
        return out


class HttpEmbeddingProvider(EmbeddingProvider):
    """OpenAI-compatible HTTP `/embeddings` provider reading API credentials from env."""

    provider_name = "http"

    def __init__(
        self,
        *,
        base_url: str,
        model_id: str,
        model_version: str = "v1",
        dimension: int = 1536,
        api_key_env: str = "NEXUS_EMBEDDING_API_KEY",
        timeout_seconds: float = 15.0,
    ) -> None:
        if dimension <= 0:
            raise ValueError("Embedding dimension must be positive")
        self.base_url = base_url.rstrip("/")
        self.model_id = model_id
        self.model_version = model_version
        self.dimension = dimension
        self.api_key_env = api_key_env
        self.timeout_seconds = timeout_seconds

    def embed_texts(self, texts: list[str]) -> list[list[float]]:
        if not texts:
            return []
        load_dotenv_into_env()
        api_key = os.environ.get(self.api_key_env, "").strip()
        if not api_key:
            raise ProviderUnavailableError(
                f"Embedding API credential environment variable '{self.api_key_env}' is not set"
            )
        endpoint = (
            self.base_url
            if self.base_url.endswith("/embeddings")
            else f"{self.base_url}/embeddings"
        )
        body = json.dumps({"model": self.model_id, "input": texts}).encode("utf-8")
        req = urllib.request.Request(
            endpoint,
            data=body,
            method="POST",
            headers={
                "Content-Type": "application/json",
                "Authorization": f"Bearer {api_key}",
                "User-Agent": "NexusDB-Semantic/0.1",
            },
        )
        try:
            with urllib.request.urlopen(req, timeout=self.timeout_seconds) as resp:  # noqa: S310
                parsed: dict[str, Any] = json.loads(resp.read().decode("utf-8"))
        except urllib.error.HTTPError as exc:
            raise ProviderUnavailableError(f"Embedding endpoint returned HTTP {exc.code}") from exc
        except (urllib.error.URLError, TimeoutError, OSError, json.JSONDecodeError) as exc:
            raise ProviderUnavailableError(f"Embedding provider unavailable: {exc}") from exc

        data = parsed.get("data")
        if not isinstance(data, list) or len(data) != len(texts):
            raise ProviderUnavailableError(
                "Embedding response payload missing expected vector list"
            )
        vectors: list[list[float]] = []
        for item in sorted(data, key=lambda d: int(d.get("index", 0))):
            raw_vec = item.get("embedding")
            if not isinstance(raw_vec, list):
                raise ProviderUnavailableError("Embedding entry missing 'embedding' array")
            if len(raw_vec) != self.dimension:
                raise DimensionMismatchError(
                    f"Provider returned dimension {len(raw_vec)}, expected {self.dimension}"
                )
            vectors.append([float(x) for x in raw_vec])
        return vectors


def build_embedding_provider(
    provider: str = "local",
    *,
    model_id: str | None = None,
    model_version: str = "v1",
    dimension: int = 128,
    base_url: str | None = None,
    api_key_env: str = "NEXUS_EMBEDDING_API_KEY",
) -> EmbeddingProvider:
    """Instantiate an EmbeddingProvider by name cleanly."""
    kind = provider.strip().lower()
    if kind in ("local", "local_hash"):
        return LocalHashEmbeddingProvider(
            model_id=model_id or "nexus-local-hash",
            model_version=model_version,
            dimension=dimension,
        )
    if kind == "http":
        if not base_url:
            raise ProviderUnavailableError("HTTP embedding provider requires 'base_url'")
        return HttpEmbeddingProvider(
            base_url=base_url,
            model_id=model_id or "text-embedding-3-small",
            model_version=model_version,
            dimension=dimension,
            api_key_env=api_key_env,
        )
    raise ProviderUnavailableError(f"Unsupported embedding provider '{provider}'")
