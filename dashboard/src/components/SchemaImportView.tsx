import { useEffect, useState } from 'react';
import { DashboardApiClient } from '../api';

interface Props {
  api: DashboardApiClient;
  database: string;
  collection: string;
  isAdmin: boolean;
  canWrite: boolean;
  onRefreshMetrics: () => void;
  onError: (msg: string) => void;
}

export function SchemaImportView({
  api,
  database,
  collection,
  isAdmin,
  canWrite,
  onRefreshMetrics,
  onError,
}: Props) {
  const [sub, setSub] = useState<'schema' | 'import'>('schema');
  const [schemaData, setSchemaData] = useState<Record<string, unknown> | null>(null);
  const [drift, setDrift] = useState<Array<Record<string, unknown>>>([]);
  const [rulesText, setRulesText] = useState(
    '{\n  "mode": "warn",\n  "required_fields": [],\n  "field_types": {}\n}'
  );

  const [format, setFormat] = useState<'jsonl' | 'csv' | 'json'>('csv');
  const [content, setContent] = useState('name,category,price_usd\nRouter,networking,149\nSSD Dock,storage,89');
  const [preview, setPreview] = useState<Record<string, unknown> | null>(null);
  const [jobRes, setJobRes] = useState<Record<string, unknown> | null>(null);

  async function loadSchema() {
    if (!database || !collection) return;
    try {
      const [sch, dr] = await Promise.all([
        api.getSchema(database, collection),
        api.getDriftEvents(database, collection),
      ]);
      setSchemaData(sch);
      if (sch.enforced) setRulesText(JSON.stringify(sch.enforced, null, 2));
      setDrift(dr.drift_events);
    } catch (err) {
      onError((err as Error).message);
    }
  }

  useEffect(() => {
    void loadSchema();
  }, [database, collection]);

  function handleFile(e: React.ChangeEvent<HTMLInputElement>) {
    const f = e.target.files?.[0];
    if (!f) return;
    if (f.name.toLowerCase().endsWith('.csv')) setFormat('csv');
    else if (f.name.toLowerCase().endsWith('.json')) setFormat('json');
    else setFormat('jsonl');
    const reader = new FileReader();
    reader.onload = () => {
      if (typeof reader.result === 'string') setContent(reader.result);
    };
    reader.readAsText(f);
  }

  const observed = (schemaData?.observed ?? {}) as {
    document_count?: number;
    schema_version?: number;
    fields?: Record<string, { types?: string[]; present_count?: number; mixed_type?: boolean }>;
  };

  return (
    <div>
      <div style={{ marginBottom: 16 }}>
        <div className="segmented">
          <button className={sub === 'schema' ? 'active' : ''} onClick={() => setSub('schema')}>
            Schema & Validation
          </button>
          <button className={sub === 'import' ? 'active' : ''} onClick={() => setSub('import')}>
            Import Dataset
          </button>
        </div>
      </div>

      {sub === 'schema' ? (
        <div className="equal-2">
          <div className="panel">
            <div className="panel-head">
              <h3 className="panel-title">
                Observed Fields (v{observed.schema_version ?? 0} · {observed.document_count ?? 0} docs)
              </h3>
              <button className="ghost small" onClick={loadSchema}>
                Refresh
              </button>
            </div>
            <table className="clean-table">
              <thead>
                <tr>
                  <th>Field</th>
                  <th>Types</th>
                  <th>Coverage</th>
                </tr>
              </thead>
              <tbody>
                {Object.entries(observed.fields ?? {}).map(([fp, info]) => {
                  const docs = observed.document_count || 1;
                  const pct = Math.round(((info.present_count ?? 0) / docs) * 100);
                  return (
                    <tr key={fp}>
                      <td>
                        <code>{fp}</code>
                      </td>
                      <td>
                        {(info.types ?? []).join(', ')}
                        {info.mixed_type && (
                          <span className="chip accent" style={{ marginLeft: 6 }}>
                            mixed
                          </span>
                        )}
                      </td>
                      <td>{pct}%</td>
                    </tr>
                  );
                })}
              </tbody>
            </table>
            {drift.length > 0 && (
              <div style={{ marginTop: 14 }}>
                <span className="section-label">Recent Drift ({drift.length})</span>
                <pre className="code-box" style={{ maxHeight: 160 }}>
                  {JSON.stringify(drift.slice(-10), null, 2)}
                </pre>
              </div>
            )}
          </div>

          <div className="panel">
            <div className="panel-head">
              <h3 className="panel-title">Enforced Rules</h3>
              <button
                className="primary small"
                disabled={!isAdmin}
                onClick={async () => {
                  try {
                    await api.setSchemaRules(database, collection, JSON.parse(rulesText));
                    await loadSchema();
                  } catch (err) {
                    onError((err as Error).message);
                  }
                }}
              >
                Save Rules
              </button>
            </div>
            <textarea
              className="mono"
              rows={9}
              value={rulesText}
              onChange={(e) => setRulesText(e.target.value)}
            />
          </div>
        </div>
      ) : (
        <div className="panel">
          <div className="panel-head">
            <h3 className="panel-title">Import CSV, JSONL, or JSON Array into {collection}</h3>
            <div className="flex-row">
              <input type="file" accept=".csv,.jsonl,.json" onChange={handleFile} />
              <select
                value={format}
                onChange={(e) => setFormat(e.target.value as 'jsonl' | 'csv' | 'json')}
              >
                <option value="csv">CSV</option>
                <option value="jsonl">JSONL</option>
                <option value="json">JSON Array</option>
              </select>
            </div>
          </div>
          <textarea
            className="mono"
            rows={7}
            value={content}
            onChange={(e) => setContent(e.target.value)}
          />
          <div className="flex-row" style={{ marginTop: 10 }}>
            <button
              className="ghost"
              onClick={async () => {
                try {
                  setPreview(await api.previewIngestion({ database, collection, content, format }));
                } catch (err) {
                  onError((err as Error).message);
                }
              }}
            >
              Preview Rows
            </button>
            <button
              className="primary"
              disabled={!canWrite}
              onClick={async () => {
                try {
                  const rep = await api.runIngestionJob({ database, collection, content, format });
                  setJobRes(rep);
                  onRefreshMetrics();
                } catch (err) {
                  onError((err as Error).message);
                }
              }}
            >
              Import Now
            </button>
          </div>
          {preview && (
            <div className="notice ok" style={{ marginTop: 12 }}>
              <span>
                Preview ready: <strong>{String(preview.valid_count)}</strong> valid row(s),{' '}
                <strong>{String(preview.error_count)}</strong> error(s).
              </span>
            </div>
          )}
          {jobRes && (
            <div className="notice ok" style={{ marginTop: 12 }}>
              <span>
                Import <strong>{String(jobRes.status)}</strong> — Accepted:{' '}
                <strong>{String(jobRes.accepted_count)}</strong>, Skipped:{' '}
                <strong>{String(jobRes.skipped_duplicate_count)}</strong>, Rejected:{' '}
                <strong>{String(jobRes.rejected_count)}</strong>
              </span>
            </div>
          )}
        </div>
      )}
    </div>
  );
}
