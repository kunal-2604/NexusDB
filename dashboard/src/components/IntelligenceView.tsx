import { useEffect, useState } from 'react';
import { DashboardApiClient } from '../api';

interface Props {
  api: DashboardApiClient;
  database: string;
  collection: string;
  canWrite: boolean;
  onRefreshMetrics: () => void;
  onError: (msg: string) => void;
}

export function IntelligenceView({
  api,
  database,
  collection,
  canWrite,
  onRefreshMetrics,
  onError,
}: Props) {
  const [mode, setMode] = useState<'ask' | 'semantic' | 'agent'>('semantic');

  // Ask AI
  const [question, setQuestion] = useState('List top items ordered by price descending');
  const [aiResult, setAiResult] = useState<Record<string, unknown> | null>(null);
  const [showRawAi, setShowRawAi] = useState(false);

  // Semantic Search
  const [semQuery, setSemQuery] = useState('fast durable NVMe storage');
  const [semFilter, setSemFilter] = useState('');
  const [semStatus, setSemStatus] = useState<Record<string, unknown> | null>(null);
  const [semResult, setSemResult] = useState<Record<string, unknown> | null>(null);

  // Controlled Agent
  const [goal, setGoal] = useState('Inspect collection schema and suggest helpful indexes');
  const [agentRes, setAgentRes] = useState<Record<string, unknown> | null>(null);

  async function loadSemStatus() {
    if (!database || !collection) return;
    try {
      setSemStatus(await api.semanticStatus(database, collection));
    } catch {
      setSemStatus(null);
    }
  }

  useEffect(() => {
    setSemResult(null);
    void loadSemStatus();
  }, [database, collection]);

  async function handleAsk() {
    onError('');
    try {
      setAiResult(await api.aiQuery({ database, question, max_limit: 20 }));
    } catch (err) {
      onError((err as Error).message);
    }
  }

  async function handleSemanticSearch() {
    onError('');
    try {
      const flt = semFilter.trim()
        ? (JSON.parse(semFilter) as Record<string, unknown>)
        : undefined;
      setSemResult(
        await api.semanticSearch({ database, collection, query: semQuery, top_k: 5, filter: flt })
      );
      await loadSemStatus();
    } catch (err) {
      onError((err as Error).message);
    }
  }

  async function handleBuildIndex(reindex: boolean) {
    onError('');
    try {
      setSemStatus(await api.semanticIndex({ database, collection, reindex }));
    } catch (err) {
      onError((err as Error).message);
    }
  }

  async function handleAgent(approved?: { tool: string; arguments: Record<string, unknown> }) {
    onError('');
    try {
      const allowed = [
        'inspect_collection',
        'get_schema',
        'execute_read_only_query',
        'explain_query',
        'recommend_index',
      ];
      if (approved) allowed.push(approved.tool);
      const res = await api.runAgent({
        database,
        collection,
        goal,
        allowed_tools: allowed,
        approved_actions: approved ? [approved] : undefined,
      });
      setAgentRes(res);
      if (approved) onRefreshMetrics();
    } catch (err) {
      onError((err as Error).message);
    }
  }

  const hits = (semResult?.hits ?? []) as Array<{
    doc_id: string;
    score: number;
    document: Record<string, unknown>;
  }>;
  const aiDocs = (aiResult?.documents ?? []) as Array<Record<string, unknown>>;
  const pending = agentRes?.pending_approval as
    | { tool: string; arguments: Record<string, unknown>; reason?: string }
    | undefined;

  return (
    <div>
      <div style={{ marginBottom: 16 }}>
        <div className="segmented">
          <button
            className={mode === 'semantic' ? 'active' : ''}
            onClick={() => setMode('semantic')}
          >
            Semantic Search (Local)
          </button>
          <button className={mode === 'ask' ? 'active' : ''} onClick={() => setMode('ask')}>
            Natural Language AI (Groq)
          </button>
          <button className={mode === 'agent' ? 'active' : ''} onClick={() => setMode('agent')}>
            Controlled Agent
          </button>
        </div>
      </div>

      {mode === 'semantic' && (
        <div className="panel">
          <div className="panel-head">
            <div>
              <h3 className="panel-title">Hybrid Vector + Filter Search</h3>
              <span className="muted">
                {semStatus?.indexed
                  ? `${String(semStatus.vector_count)} vectors indexed (${String(
                      semStatus.model_id
                    )} · ${String(semStatus.dimension)}d)`
                  : 'Build vectors once to enable similarity search on this collection.'}
              </span>
            </div>
            <div className="flex-row">
              <button
                className="ghost small"
                disabled={!canWrite}
                onClick={() => handleBuildIndex(false)}
              >
                {semStatus?.indexed ? 'Sync Vectors' : 'Build Vectors'}
              </button>
              {Boolean(semStatus?.indexed) && (
                <button
                  className="ghost small"
                  disabled={!canWrite}
                  onClick={() => handleBuildIndex(true)}
                >
                  Rebuild
                </button>
              )}
            </div>
          </div>

          <div className="flex-row" style={{ marginBottom: 10 }}>
            <input
              value={semQuery}
              onChange={(e) => setSemQuery(e.target.value)}
              placeholder="Describe what you're looking for..."
              style={{ flex: 2, minWidth: 220 }}
            />
            <input
              className="mono"
              value={semFilter}
              onChange={(e) => setSemFilter(e.target.value)}
              placeholder='Optional filter e.g. {"category":"storage"}'
              style={{ flex: 1, minWidth: 180 }}
            />
            <button className="primary" onClick={handleSemanticSearch}>
              Search
            </button>
          </div>

          {hits.map((h) => (
            <div key={h.doc_id} className="doc-item" style={{ cursor: 'default' }}>
              <div className="flex-row" style={{ justifyContent: 'space-between', marginBottom: 6 }}>
                <code>{h.doc_id}</code>
                <span className="chip accent">similarity {(h.score * 100).toFixed(1)}%</span>
              </div>
              <pre className="code-box" style={{ maxHeight: 160 }}>
                {JSON.stringify(h.document, null, 2)}
              </pre>
            </div>
          ))}
        </div>
      )}

      {mode === 'ask' && (
        <div className="panel">
          <div className="panel-head">
            <div>
              <h3 className="panel-title">Ask Your Database</h3>
              <span className="muted">
                Translates English questions into read-only validated queries using Groq.
              </span>
            </div>
            {aiResult && (
              <button className="ghost small" onClick={() => setShowRawAi((v) => !v)}>
                {showRawAi ? 'Hide Raw JSON' : 'Inspect Telemetry'}
              </button>
            )}
          </div>
          <div className="flex-row" style={{ marginBottom: 14 }}>
            <input
              value={question}
              onChange={(e) => setQuestion(e.target.value)}
              style={{ flex: 1 }}
            />
            <button className="primary" onClick={handleAsk}>
              Ask
            </button>
          </div>
          {aiResult && (
            <>
              <div className="notice ok" style={{ marginBottom: 12 }}>
                <span>{String(aiResult.answer ?? 'Query executed.')}</span>
              </div>
              {showRawAi ? (
                <pre className="code-box">{JSON.stringify(aiResult, null, 2)}</pre>
              ) : (
                aiDocs.map((d, i) => (
                  <div key={String(d._id ?? i)} className="doc-item" style={{ cursor: 'default' }}>
                    <pre className="code-box" style={{ maxHeight: 150 }}>
                      {JSON.stringify(d, null, 2)}
                    </pre>
                  </div>
                ))
              )}
            </>
          )}
        </div>
      )}

      {mode === 'agent' && (
        <div className="panel">
          <div className="panel-head">
            <div>
              <h3 className="panel-title">Bounded Analyst Agent</h3>
              <span className="muted">
                Runs step-capped read-only inspections; schema or index writes pause for approval.
              </span>
            </div>
          </div>
          <div className="flex-row" style={{ marginBottom: 14 }}>
            <input value={goal} onChange={(e) => setGoal(e.target.value)} style={{ flex: 1 }} />
            <button className="primary" onClick={() => handleAgent()}>
              Run Analysis
            </button>
          </div>
          {agentRes?.status === 'approval_required' && pending && (
            <div className="notice warn">
              <span>
                Agent requests approval for <code>{pending.tool}</code>
              </span>
              <button
                className="primary small"
                onClick={() => handleAgent({ tool: pending.tool, arguments: pending.arguments })}
              >
                Approve & Run
              </button>
            </div>
          )}
          {agentRes && (
            <div>
              <div className="panel" style={{ background: 'var(--surface-2)' }}>
                <strong>Answer:</strong> {String(agentRes.final_answer ?? '')}
              </div>
              <pre className="code-box">{JSON.stringify(agentRes.steps ?? [], null, 2)}</pre>
            </div>
          )}
        </div>
      )}
    </div>
  );
}
