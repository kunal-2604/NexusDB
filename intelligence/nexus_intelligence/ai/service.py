"""AI orchestration service executing validated queries and non-destructive schema proposals."""

from __future__ import annotations

import json
import subprocess
import time
from pathlib import Path
from typing import Any

from nexus_intelligence.ai.context_builder import (
    PROMPT_VERSION,
    SYSTEM_QUERY_POLICY,
    SYSTEM_SCHEMA_POLICY,
    SchemaContextBuilder,
)
from nexus_intelligence.ai.models import (
    AiQueryResult,
    AiUsageMetrics,
    QuerySafetyLimits,
    SchemaIntelligenceReport,
    SchemaMappingProposal,
    StructuredQueryProposal,
    UserPermissions,
)
from nexus_intelligence.ai.providers import LLMProvider, ProviderError
from nexus_intelligence.ai.validator import ProposalValidationError, QueryProposalValidator
from nexus_intelligence.ingestion.engine_client import resolve_nexus_db_binary


def _parse_engine_query_output(stdout_text: str) -> tuple[list[dict[str, Any]], dict[str, Any]]:
    """Parse real document rows and telemetry emitted by `nexus_db query`."""
    docs: list[dict[str, Any]] = []
    telemetry: dict[str, Any] = {
        "returned": 0,
        "strategy": "unknown",
        "documents_examined": 0,
        "page_reads": 0,
        "elapsed_us": 0,
    }
    for line in stdout_text.splitlines():
        stripped = line.strip()
        if not stripped:
            continue
        if stripped.startswith("{"):
            docs.append(json.loads(stripped))
        elif stripped.startswith("Returned:"):
            for tok in stripped.split():
                if tok.startswith("strategy="):
                    telemetry["strategy"] = tok.split("=", 1)[1]
                elif tok.startswith("examined="):
                    telemetry["documents_examined"] = int(tok.split("=", 1)[1])
                elif tok.startswith("page_reads="):
                    telemetry["page_reads"] = int(tok.split("=", 1)[1])
                elif tok.startswith("elapsed_us="):
                    telemetry["elapsed_us"] = int(tok.split("=", 1)[1])
                elif tok.isdigit():
                    telemetry["returned"] = int(tok)
    if telemetry["returned"] == 0 and docs:
        telemetry["returned"] = len(docs)
    return docs, telemetry


def _summarize_with_real_telemetry(
    proposal: StructuredQueryProposal,
    docs: list[dict[str, Any]],
    telemetry: dict[str, Any],
) -> str:
    """Build result explanation grounded strictly in engine telemetry and returned documents."""
    returned = telemetry.get("returned", len(docs))
    strategy = telemetry.get("strategy", "unknown")
    examined = telemetry.get("documents_examined", 0)
    page_reads = telemetry.get("page_reads", 0)
    elapsed_us = telemetry.get("elapsed_us", 0)
    return (
        f"Executed '{proposal.operation}' on collection '{proposal.collection}' using engine "
        f"strategy '{strategy}': returned {returned} match(es), examined {examined} document(s), "
        f"performed {page_reads} page read(s) in {elapsed_us} us."
    )


class AiIntelligenceService:
    """Safely coordinates context building, bounded AI repair, validation, and engine execution."""

    def __init__(
        self,
        db_dir: str | Path,
        *,
        provider: LLMProvider | None = None,
        engine_bin: str | Path | None = None,
    ) -> None:
        self._db_dir = Path(db_dir)
        self._provider = provider
        self._exe = resolve_nexus_db_binary(engine_bin)
        self._context_builder = SchemaContextBuilder(db_dir, engine_bin=self._exe)

    def _execute_validated_query(
        self, proposal: StructuredQueryProposal
    ) -> tuple[list[dict[str, Any]], dict[str, Any]]:
        if proposal.is_write:
            raise PermissionError("Direct NL write execution is disabled; use explicit write APIs")

        payload = json.dumps(proposal.to_engine_query())
        res = subprocess.run(
            [str(self._exe), "--db", str(self._db_dir), "query", payload],
            capture_output=True,
            text=True,
            encoding="utf-8",
            check=False,
        )
        if res.returncode != 0:
            raise RuntimeError(f"Engine query execution failed: {res.stderr.strip()}")
        return _parse_engine_query_output(res.stdout)

    def run_direct_query(
        self,
        query_dict: dict[str, Any],
        *,
        permissions: UserPermissions | None = None,
        limits: QuerySafetyLimits | None = None,
    ) -> AiQueryResult:
        """Execute a structured query without an AI provider (no-provider offline mode)."""
        perms = permissions or UserPermissions()
        lim = limits or QuerySafetyLimits()
        known = set(self._context_builder.list_collections())
        proposal = QueryProposalValidator.validate_dict(
            query_dict,
            known_collections=known,
            permissions=perms,
            limits=lim,
            write_confirmed=False,
        )
        docs, telemetry = self._execute_validated_query(proposal)
        usage = AiUsageMetrics(
            provider_name="none",
            model_name="offline-direct",
            prompt_version=PROMPT_VERSION,
            status="ok",
        )
        return AiQueryResult(
            question=json.dumps(query_dict),
            proposal=proposal,
            validation_errors=[],
            documents=docs,
            engine_telemetry=telemetry,
            explanation=_summarize_with_real_telemetry(proposal, docs, telemetry),
            usage=usage,
        )

    def ask(
        self,
        question: str,
        *,
        permissions: UserPermissions | None = None,
        limits: QuerySafetyLimits | None = None,
        write_confirmed: bool = False,
    ) -> AiQueryResult:
        """Translate natural language into a validated query, repair on error, and run safely."""
        if self._provider is None:
            raise ProviderError(
                "No LLM provider configured; supply MockLLMProvider or OpenAICompatibleProvider, "
                "or use run_direct_query() in no-provider mode"
            )

        perms = permissions or UserPermissions()
        lim = limits or QuerySafetyLimits()
        known_collections = set(self._context_builder.list_collections())
        context = self._context_builder.build_query_context(perms)

        usage = AiUsageMetrics(
            provider_name=self._provider.provider_name,
            model_name=self._provider.model_name,
            prompt_version=PROMPT_VERSION,
        )
        validation_errors: list[str] = []
        base_prompt = self._context_builder.format_query_prompt(context, question)
        current_prompt = base_prompt

        proposal: StructuredQueryProposal | None = None
        t_start = time.perf_counter()

        for attempt in range(lim.max_repair_attempts + 1):
            resp = self._provider.generate_structured(
                SYSTEM_QUERY_POLICY,
                current_prompt,
                timeout_seconds=lim.timeout_seconds,
            )
            usage.prompt_tokens += resp.prompt_tokens
            usage.completion_tokens += resp.completion_tokens
            usage.model_name = resp.model_name

            try:
                proposal = QueryProposalValidator.validate_raw_json(
                    resp.raw_text,
                    known_collections=known_collections,
                    permissions=perms,
                    limits=lim,
                    write_confirmed=write_confirmed,
                )
                usage.repair_attempts = attempt
                break
            except ProposalValidationError as exc:
                err_msg = str(exc)
                validation_errors.append(err_msg)
                if attempt >= lim.max_repair_attempts:
                    usage.repair_attempts = attempt
                    usage.latency_ms = (time.perf_counter() - t_start) * 1000.0
                    usage.status = "validation_failed"
                    usage.error_summary = err_msg
                    raise ProposalValidationError(
                        f"Exceeded max repair attempts ({lim.max_repair_attempts}): {err_msg}"
                    ) from exc

                current_prompt = (
                    f"{base_prompt}\n\n"
                    f"PREVIOUS_VALIDATION_ERROR: {err_msg}\n"
                    "Repair your JSON response strictly following the allowed schema and policy."
                )

        assert proposal is not None
        docs, telemetry = self._execute_validated_query(proposal)
        usage.latency_ms = (time.perf_counter() - t_start) * 1000.0
        return AiQueryResult(
            question=question,
            proposal=proposal,
            validation_errors=validation_errors,
            documents=docs,
            engine_telemetry=telemetry,
            explanation=_summarize_with_real_telemetry(proposal, docs, telemetry),
            usage=usage,
        )

    def analyze_schema(
        self,
        collection: str,
        *,
        permissions: UserPermissions | None = None,
        timeout_seconds: float = 15.0,
    ) -> SchemaIntelligenceReport:
        """Explain drift events, flag data anomalies, and propose non-destructive mappings."""
        perms = permissions or UserPermissions()
        snapshot = self._context_builder.build_collection_schema_snapshot(collection, perms)
        fields = snapshot.get("fields", {})
        total_docs = int(snapshot.get("document_count", 0))

        drift_explanations = [
            {
                "schema_version": ev.get("schema_version", 0),
                "category": ev.get("category", ""),
                "field_path": ev.get("field_path", ""),
                "explanation": ev.get("details", ""),
                "evidence_ref": f"drift_events[v={ev.get('schema_version', 0)}]",
            }
            for ev in snapshot.get("drift_events", [])
        ]

        suspicious: list[dict[str, Any]] = []
        for path, info in fields.items():
            if info.get("mixed_type"):
                suspicious.append(
                    {
                        "field_path": path,
                        "issue": "mixed_types",
                        "summary": f"Field '{path}' observed multiple incompatible value types",
                        "evidence_ref": f"observed.fields.{path}.types",
                        "types": info.get("types", {}),
                    }
                )
            if total_docs > 0 and info.get("null_count", 0) > 0:
                suspicious.append(
                    {
                        "field_path": path,
                        "issue": "explicit_nulls",
                        "summary": (
                            f"Field '{path}' contains {info['null_count']} explicit null(s) "
                            f"out of {total_docs} document(s)"
                        ),
                        "evidence_ref": f"observed.fields.{path}.null_count",
                    }
                )
            if info.get("heterogeneous_array_count", 0) > 0:
                suspicious.append(
                    {
                        "field_path": path,
                        "issue": "heterogeneous_array",
                        "summary": f"Array '{path}' contains mixed element types",
                        "evidence_ref": f"observed.fields.{path}.array_element_types",
                    }
                )

        mapping_proposals: list[SchemaMappingProposal] = []
        usage = AiUsageMetrics(
            provider_name=self._provider.provider_name if self._provider else "none",
            model_name=self._provider.model_name if self._provider else "deterministic-offline",
            prompt_version=PROMPT_VERSION,
        )

        if self._provider is not None:
            user_prompt = f"<SCHEMA_CONTEXT>\n{json.dumps(snapshot, indent=2)}\n</SCHEMA_CONTEXT>"
            resp = self._provider.generate_structured(
                SYSTEM_SCHEMA_POLICY, user_prompt, timeout_seconds=timeout_seconds
            )
            usage.prompt_tokens = resp.prompt_tokens
            usage.completion_tokens = resp.completion_tokens
            usage.latency_ms = resp.latency_ms
            try:
                parsed = json.loads(resp.raw_text)
                for item in parsed.get("mapping_proposals", []):
                    if (
                        isinstance(item, dict)
                        and item.get("source_field")
                        and item.get("target_field")
                    ):
                        mapping_proposals.append(
                            SchemaMappingProposal(
                                source_field=str(item["source_field"]),
                                target_field=str(item["target_field"]),
                                confidence=float(item.get("confidence", 0.5)),
                                reasoning=str(item.get("reasoning", "")),
                                evidence_refs=[str(r) for r in item.get("evidence_refs", [])],
                                requires_approval=True,
                            )
                        )
            except (json.JSONDecodeError, TypeError, ValueError) as exc:
                usage.status = "mapping_parse_warning"
                usage.error_summary = str(exc)

        return SchemaIntelligenceReport(
            collection=collection,
            drift_explanations=drift_explanations,
            suspicious_patterns=suspicious,
            mapping_proposals=mapping_proposals,
            usage=usage,
        )
