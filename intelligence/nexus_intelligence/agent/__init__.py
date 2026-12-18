"""Controlled AI agent workflows and index recommendations (Phase 12)."""

from nexus_intelligence.agent.orchestrator import (
    AgentLimits,
    AgentOrchestrator,
    AgentRunResult,
    AgentStep,
)
from nexus_intelligence.agent.recommender import IndexRecommendation, IndexRecommender
from nexus_intelligence.agent.tools import (
    DEFAULT_READ_ONLY_TOOLS,
    PRIVILEGED_TOOLS,
    TOOL_DEFINITIONS,
    AgentToolBackend,
    ApprovalRequiredError,
    GatewayAgentToolBackend,
    ToolDefinition,
    ToolExecutionError,
    ToolPermissionError,
    ToolValidationError,
    canonicalize_action,
    is_action_approved,
    validate_tool_call,
)

__all__ = [
    "AgentLimits",
    "AgentOrchestrator",
    "AgentRunResult",
    "AgentStep",
    "AgentToolBackend",
    "ApprovalRequiredError",
    "DEFAULT_READ_ONLY_TOOLS",
    "GatewayAgentToolBackend",
    "IndexRecommendation",
    "IndexRecommender",
    "PRIVILEGED_TOOLS",
    "TOOL_DEFINITIONS",
    "ToolDefinition",
    "ToolExecutionError",
    "ToolPermissionError",
    "ToolValidationError",
    "canonicalize_action",
    "is_action_approved",
    "validate_tool_call",
]
