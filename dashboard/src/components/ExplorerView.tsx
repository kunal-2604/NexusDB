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

function summarizeFields(doc: Record<string, unknown>): Array<[string, string]> {
  return Object.entries(doc)
    .filter(([k]) => k !== '_id')
    .slice(0, 5)
    .map(([k, v]) => {
      const str = typeof v === 'string' ? v : JSON.stringify(v);
      return [k, str.length > 44 ? `${str.slice(0, 44)}…` : str];
    });
}

export function ExplorerView({
  api,
  database,
  collection,
  canWrite,
  onRefreshMetrics,
  onError,
}: Props) {
  const [docs, setDocs] = useState<Array<Record<string, unknown>>>([]);
  const [selected, setSelected] = useState<Record<string, unknown> | null>(null);
  const [quickFilter, setQuickFilter] = useState('{}');
  const [showInsert, setShowInsert] = useState(false);
  const [insertJson, setInsertJson] = useState('{\n  "name": "New record",\n  "status": "active"\n}');
  const [patchJson, setPatchJson] = useState('{\n  "$set": { "status": "verified" }\n}');
  const [skip, setSkip] = useState(0);

  async function load(nextSkip = skip) {
    if (!database || !collection) return;
    onError('');
    try {
      const flt = quickFilter.trim()
        ? (JSON.parse(quickFilter) as Record<string, unknown>)
        : {};
      const res = await api.runQuery(database, collection, {
        operation: 'find',
        filter: flt,
        limit: 20,
        skip: nextSkip,
      });
      const list = (res.documents ?? []) as Array<Record<string, unknown>>;
      setDocs(list);
      setSelected((prev) => {
        if (!prev) return list[0] ?? null;
        return list.find((d) => d._id === prev._id) ?? list[0] ?? null;
      });
    } catch (err) {
      onError((err as Error).message);
    }
  }

  useEffect(() => {
    setSkip(0);
    setSelected(null);
    void load(0);
  }, [database, collection]);

  async function handleInsert() {
    try {
      const doc = JSON.parse(insertJson) as Record<string, unknown>;
      await api.insertDocument(database, collection, doc);
      setShowInsert(false);
      await load(0);
      onRefreshMetrics();
    } catch (err) {
      onError((err as Error).message);
    }
  }

  async function handlePatch() {
    if (!selected || typeof selected._id !== 'string') return;
    try {
      const patch = JSON.parse(patchJson) as Record<string, unknown>;
      await api.updateDocument(database, collection, selected._id, patch);
      await load(skip);
      onRefreshMetrics();
    } catch (err) {
      onError((err as Error).message);
    }
  }

  async function handleDelete(id: string) {
    try {
      await api.deleteDocument(database, collection, id);
      if (selected?._id === id) setSelected(null);
      await load(skip);
      onRefreshMetrics();
    } catch (err) {
      onError((err as Error).message);
    }
  }

  return (
    <div>
      <div className="panel" style={{ padding: '12px 16px' }}>
        <div className="flex-row" style={{ justifyContent: 'space-between' }}>
          <div className="flex-row" style={{ flex: 1 }}>
            <input
              className="mono"
              aria-label="Filter JSON"
              placeholder='Filter JSON e.g. {"category": "storage"}'
              value={quickFilter}
              onChange={(e) => setQuickFilter(e.target.value)}
              style={{ flex: 1, minWidth: 220 }}
            />
            <button className="ghost" onClick={() => load(0)}>
              Filter
            </button>
          </div>
          <div className="flex-row">
            <button
              className="ghost small"
              disabled={skip === 0}
              onClick={() => {
                const n = Math.max(0, skip - 20);
                setSkip(n);
                void load(n);
              }}
            >
              Prev
            </button>
            <button
              className="ghost small"
              disabled={docs.length < 20}
              onClick={() => {
                const n = skip + 20;
                setSkip(n);
                void load(n);
              }}
            >
              Next
            </button>
            <button
              className="primary"
              disabled={!canWrite}
              onClick={() => setShowInsert((v) => !v)}
            >
              {showInsert ? 'Cancel' : '+ New Document'}
            </button>
          </div>
        </div>

        {showInsert && (
          <div style={{ marginTop: 14, paddingTop: 14, borderTop: '1px solid var(--border)' }}>
            <span className="section-label">Insert JSON Document</span>
            <textarea
              className="mono"
              rows={5}
              value={insertJson}
              onChange={(e) => setInsertJson(e.target.value)}
            />
            <div className="flex-row" style={{ marginTop: 8 }}>
              <button className="primary" onClick={handleInsert}>
                Save Document
              </button>
            </div>
          </div>
        )}
      </div>

      <div className="split-2">
        <div>
          {docs.map((doc) => {
            const id = String(doc._id ?? '');
            const active = selected?._id === doc._id;
            const pairs = summarizeFields(doc);
            return (
              <div
                key={id}
                className={`doc-item ${active ? 'selected' : ''}`}
                onClick={() => setSelected(doc)}
              >
                <div className="flex-row" style={{ justifyContent: 'space-between', marginBottom: 6 }}>
                  <code style={{ fontSize: 12.5, fontWeight: 700 }}>{id}</code>
                  <button
                    className="danger-soft small"
                    disabled={!canWrite}
                    onClick={(e) => {
                      e.stopPropagation();
                      void handleDelete(id);
                    }}
                  >
                    Delete
                  </button>
                </div>
                <div className="flex-row">
                  {pairs.map(([k, v]) => (
                    <span key={k} className="chip">
                      <span>{k}:</span>
                      <strong>{v}</strong>
                    </span>
                  ))}
                </div>
              </div>
            );
          })}
          {docs.length === 0 && (
            <div className="panel muted" style={{ textAlign: 'center', padding: 36 }}>
              No documents match this filter in <strong>{collection}</strong>.
            </div>
          )}
        </div>

        <div className="panel">
          <div className="panel-head">
            <h3 className="panel-title">Document Inspector</h3>
            {selected && <span className="chip accent">{String(selected._id)}</span>}
          </div>
          {selected ? (
            <>
              <pre className="code-box">{JSON.stringify(selected, null, 2)}</pre>
              {canWrite && (
                <div style={{ marginTop: 14 }}>
                  <span className="section-label">Quick Patch ($set / $unset)</span>
                  <textarea
                    className="mono"
                    rows={4}
                    value={patchJson}
                    onChange={(e) => setPatchJson(e.target.value)}
                  />
                  <div className="flex-row" style={{ marginTop: 8 }}>
                    <button className="ghost" onClick={handlePatch}>
                      Apply Update
                    </button>
                  </div>
                </div>
              )}
            </>
          ) : (
            <p className="muted">Select any document on the left to inspect or edit it.</p>
          )}
        </div>
      </div>
    </div>
  );
}
