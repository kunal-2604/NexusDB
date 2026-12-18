import { useEffect, useState } from 'react';
import { DashboardApiClient, IndexRecommendation } from '../api';

interface Props {
  api: DashboardApiClient;
  database: string;
  collection: string;
  isAdmin: boolean;
  onRefreshMetrics: () => void;
  onError: (msg: string) => void;
}

export function QueryView({
  api,
  database,
  collection,
  isAdmin,
  onRefreshMetrics,
  onError,
}: Props) {
  const [filterText, setFilterText] = useState('{}');
  const [sortText, setSortText] = useState('');
  const [limit, setLimit] = useState(20);
  const [mode, setMode] = useState<'results' | 'explain'>('results');
  const [docs, setDocs] = useState<Array<Record<string, unknown>>>([]);
  const [plan, setPlan] = useState<Record<string, unknown> | null>(null);
  const [indexes, setIndexes] = useState<
    Array<{ name: string; field_path: string; type: string; unique: boolean }>
  >([]);
  const [recs, setRecs] = useState<IndexRecommendation[]>([]);
  const [newIdxField, setNewIdxField] = useState('');
  const [newIdxType, setNewIdxType] = useState<'hash' | 'btree'>('hash');

  async function refreshIndexes() {
    if (!database || !collection) return;
    try {
      const [idxResp, recResp] = await Promise.all([
        api.listIndexes(database, collection),
        api.recommendIndexes(database, collection),
      ]);
      setIndexes(idxResp.indexes);
      setRecs(recResp.recommendations);
    } catch (err) {
      onError((err as Error).message);
    }
  }

  useEffect(() => {
    setDocs([]);
    setPlan(null);
    void refreshIndexes();
  }, [database, collection]);

  async function run(op: 'find' | 'explain') {
    onError('');
    try {
      const body: {
        operation: 'find' | 'explain';
        filter: Record<string, unknown>;
        sort?: Record<string, number>;
        limit: number;
      } = {
        operation: op,
        filter: filterText.trim() ? (JSON.parse(filterText) as Record<string, unknown>) : {},
        limit,
      };
      if (sortText.trim()) {
        body.sort = JSON.parse(sortText) as Record<string, number>;
      }
      const res = await api.runQuery(database, collection, body);
      if (op === 'find') {
        setDocs((res.documents ?? []) as Array<Record<string, unknown>>);
        setPlan((res.explain ?? null) as Record<string, unknown> | null);
        setMode('results');
      } else {
        setPlan((res.explain ?? res) as Record<string, unknown>);
        setMode('explain');
      }
      await refreshIndexes();
    } catch (err) {
      onError((err as Error).message);
    }
  }

  async function createIdx(field: string, type: 'hash' | 'btree', explicitName?: string) {
    if (!field.trim()) return;
    try {
      const cleanName =
        explicitName || `idx_${type}_${field.trim().replace(/[^a-zA-Z0-9_]/g, '_')}`;
      await api.createIndex(database, collection, {
        name: cleanName,
        field_path: field.trim(),
        type,
      });
      setNewIdxField('');
      onRefreshMetrics();
      await refreshIndexes();
    } catch (err) {
      onError((err as Error).message);
    }
  }

  return (
    <div>
      <div className="split-2">
        <div className="panel">
          <div className="panel-head">
            <h3 className="panel-title">Query Builder</h3>
            <div className="flex-row">
              <button className="primary" onClick={() => run('find')}>
                Run Query
              </button>
              <button className="ghost" onClick={() => run('explain')}>
                Explain Plan
              </button>
            </div>
          </div>
          <div className="field-group">
            <label>Filter Expression (JSON)</label>
            <textarea
              className="mono"
              rows={4}
              value={filterText}
              onChange={(e) => setFilterText(e.target.value)}
            />
          </div>
          <div className="equal-2">
            <div className="field-group">
              <label>Sort (optional JSON)</label>
              <input
                className="mono"
                placeholder='{"price_usd": -1}'
                value={sortText}
                onChange={(e) => setSortText(e.target.value)}
              />
            </div>
            <div className="field-group">
              <label>Max Rows</label>
              <input
                type="number"
                min={1}
                max={1000}
                value={limit}
                onChange={(e) => setLimit(Number(e.target.value))}
              />
            </div>
          </div>
        </div>

        <div className="panel">
          <div className="panel-head">
            <h3 className="panel-title">Indexes on {collection}</h3>
            {isAdmin && (
              <div className="flex-row">
                <input
                  placeholder="field.path"
                  value={newIdxField}
                  onChange={(e) => setNewIdxField(e.target.value)}
                  style={{ width: 130 }}
                />
                <select
                  value={newIdxType}
                  onChange={(e) => setNewIdxType(e.target.value as 'hash' | 'btree')}
                >
                  <option value="hash">hash</option>
                  <option value="btree">btree</option>
                </select>
                <button
                  className="ghost small"
                  onClick={() => createIdx(newIdxField, newIdxType)}
                >
                  + Add
                </button>
              </div>
            )}
          </div>
          <div className="flex-row" style={{ marginBottom: 10 }}>
            {indexes.map((idx) => (
              <span key={idx.name} className="chip">
                <strong>{idx.name}</strong> · {idx.field_path} ({idx.type})
                {isAdmin && idx.name !== '_id_primary' && (
                  <button
                    className="danger-soft small"
                    style={{ padding: '1px 6px', marginLeft: 4 }}
                    onClick={() => api.dropIndex(database, collection, idx.name).then(refreshIndexes)}
                  >
                    ×
                  </button>
                )}
              </span>
            ))}
          </div>
          {recs.length > 0 && (
            <div style={{ paddingTop: 10, borderTop: '1px solid var(--border)' }}>
              <span className="section-label">Suggested Indexes</span>
              <div className="flex-row">
                {recs.map((r) => (
                  <button
                    key={r.field_path}
                    className="ghost small"
                    disabled={!isAdmin}
                    title={r.reason}
                    onClick={() =>
                      createIdx(r.field_path, r.recommended_type, r.suggested_name)
                    }
                  >
                    + {r.field_path} ({r.recommended_type})
                  </button>
                ))}
              </div>
            </div>
          )}
        </div>
      </div>

      <div className="panel">
        <div className="panel-head">
          <div className="segmented">
            <button className={mode === 'results' ? 'active' : ''} onClick={() => setMode('results')}>
              Results ({docs.length})
            </button>
            <button className={mode === 'explain' ? 'active' : ''} onClick={() => setMode('explain')}>
              Execution Plan
            </button>
          </div>
          {plan && (
            <div className="flex-row">
              <span className="chip accent">
                Strategy: <strong>{String(plan.strategy ?? plan.scan_type ?? 'Scan')}</strong>
              </span>
              {Boolean(plan.index_name) && (
                <span className="chip">
                  Index: <strong>{String(plan.index_name)}</strong>
                </span>
              )}
            </div>
          )}
        </div>

        {mode === 'results' ? (
          docs.length > 0 ? (
            <pre className="code-box">{JSON.stringify(docs, null, 2)}</pre>
          ) : (
            <p className="muted">Run a query above to inspect matching documents.</p>
          )
        ) : (
          <pre className="code-box">
            {plan ? JSON.stringify(plan, null, 2) : '// Click Explain Plan to view execution telemetry'}
          </pre>
        )}
      </div>
    </div>
  );
}
