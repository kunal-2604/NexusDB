import { useState } from 'react';
import { DashboardApiClient, DatabaseMetrics, StudioStatus } from '../api';

interface Props {
  api: DashboardApiClient;
  database: string;
  collection: string;
  metrics: DatabaseMetrics | null;
  isAdmin: boolean;
  hasApiKey: boolean;
  endpointUrl: string;
  studioStatus: StudioStatus | null;
  onRefresh: () => void;
  onError: (msg: string) => void;
}

type Lang = 'python' | 'fastapi' | 'node' | 'cli';

export function ConnectHealthView({
  api,
  database,
  collection,
  metrics,
  isAdmin,
  hasApiKey,
  endpointUrl,
  studioStatus,
  onRefresh,
  onError,
}: Props) {
  const [lang, setLang] = useState<Lang>('python');
  const [copied, setCopied] = useState(false);
  const [backupOut, setBackupOut] = useState<string>('');

  const db = database || 'myapp';
  const col = collection || 'items';
  const activeUrl =
    studioStatus?.gateway.healthy
      ? studioStatus.gateway.url
      : studioStatus?.engine.healthy
      ? studioStatus.engine.url
      : endpointUrl;
  const keyExpr = hasApiKey ? 'os.environ["NEXUS_API_KEY"]' : 'None';

  const snippets: Record<Lang, string> = {
    python: `import os
from nexus_intelligence.sdk import NexusClient

with NexusClient("${activeUrl}", api_key=${keyExpr}) as client:
    col = client.database("${db}").collection("${col}")
    col.insert({"name": "sample", "status": "active"})
    print(col.find({"status": "active"}, limit=10))`,

    fastapi: `import os
from fastapi import FastAPI
from nexus_intelligence.sdk import NexusClient

app = FastAPI()
nexus = NexusClient("${activeUrl}", api_key=${keyExpr})

@app.get("/api/${col}")
def list_records():
    return {"items": nexus.database("${db}").collection("${col}").find({}, limit=50)}`,

    node: `const res = await fetch("${activeUrl}/v1/databases/${db}/collections/${col}/query", {
  method: "POST",
  headers: {
    "Content-Type": "application/json",${hasApiKey ? '\n    "Authorization": `Bearer ${process.env.NEXUS_API_KEY}`,' : ''}
  },
  body: JSON.stringify({ operation: "find", filter: {}, limit: 20 }),
});
console.log(await res.json());`,

    cli: `nexus status
nexus connect --db ${db}
nexus db --db "${studioStatus?.engine.data_dir ?? './my_app_data'}/${db}" backup ./backups/snap_01`,
  };

  async function runBackup() {
    onError('');
    try {
      const res = await api.backup(database);
      setBackupOut(
        `Verified backup "${String(res.backup_name)}" created (${String(
          ((res.manifest as { files?: unknown[] } | undefined)?.files ?? []).length
        )} files hashed with SHA-256).`
      );
      onRefresh();
    } catch (err) {
      onError((err as Error).message);
    }
  }

  return (
    <div>
      <div className="stat-row">
        <div className="stat-tile">
          <span className="section-label">Documents</span>
          <div className="val">{metrics?.total_documents ?? 0}</div>
        </div>
        <div className="stat-tile">
          <span className="section-label">Indexes</span>
          <div className="val">{metrics?.total_indexes ?? 0}</div>
        </div>
        <div className="stat-tile">
          <span className="section-label">Cache Hit Ratio</span>
          <div className="val">
            {metrics ? `${(metrics.buffer_pool.cache_hit_ratio * 100).toFixed(1)}%` : '0.0%'}
          </div>
        </div>
        <div className="stat-tile">
          <span className="section-label">WAL LSN</span>
          <div className="val">
            {metrics ? `${metrics.wal.flushed_lsn} / ${metrics.wal.last_lsn}` : '0 / 0'}
          </div>
        </div>
        <div className="stat-tile">
          <span className="section-label">Page I/O (R / W)</span>
          <div className="val">
            {metrics
              ? `${metrics.buffer_pool.page_reads} / ${metrics.buffer_pool.page_writes}`
              : '0 / 0'}
          </div>
        </div>
      </div>

      <div className="panel">
        <div className="panel-head">
          <div>
            <h3 className="panel-title">Connect Your Backend Application</h3>
            <span className="muted">
              Endpoint: <code>{activeUrl}</code>
            </span>
          </div>
          <div className="flex-row">
            {isAdmin && database && (
              <button className="ghost" onClick={runBackup}>
                Create Verified Backup
              </button>
            )}
            <button
              className="primary"
              onClick={async () => {
                await navigator.clipboard.writeText(snippets[lang]);
                setCopied(true);
                setTimeout(() => setCopied(false), 1800);
              }}
            >
              {copied ? 'Copied' : 'Copy Code'}
            </button>
          </div>
        </div>

        {backupOut && (
          <div className="notice ok" style={{ marginBottom: 12 }}>
            <span>{backupOut}</span>
          </div>
        )}

        <div className="segmented" style={{ marginBottom: 12 }}>
          {(
            [
              ['python', 'Python SDK'],
              ['fastapi', 'FastAPI'],
              ['node', 'Node.js / TS'],
              ['cli', 'CLI'],
            ] as Array<[Lang, string]>
          ).map(([k, label]) => (
            <button
              key={k}
              className={lang === k ? 'active' : ''}
              onClick={() => setLang(k)}
            >
              {label}
            </button>
          ))}
        </div>

        <pre className="code-box">{snippets[lang]}</pre>
      </div>
    </div>
  );
}
