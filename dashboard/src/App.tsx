import { useEffect, useMemo, useState } from 'react';
import {
  AuthPrincipal,
  DashboardApiClient,
  DatabaseMetrics,
  StudioStatus,
  studioRequest,
} from './api';
import { ConnectHealthView } from './components/ConnectHealthView';
import { ExplorerView } from './components/ExplorerView';
import { IntelligenceView } from './components/IntelligenceView';
import { QueryView } from './components/QueryView';
import { SchemaImportView } from './components/SchemaImportView';

type TabKey = 'explorer' | 'query' | 'schema' | 'intelligence' | 'connect';
type ThemeName = 'obsidian' | 'alabaster' | 'forest' | 'cobalt';

export default function App() {
  const [theme, setTheme] = useState<ThemeName>(() => {
    const saved = localStorage.getItem('nexus_theme') as ThemeName | null;
    return saved && ['obsidian', 'alabaster', 'forest', 'cobalt'].includes(saved)
      ? saved
      : 'obsidian';
  });

  const [baseUrl, setBaseUrl] = useState(
    () => window.location.origin || 'http://127.0.0.1:8787'
  );
  const [apiKey, setApiKey] = useState('');
  const [dataDir, setDataDir] = useState('');
  const [enginePort, setEnginePort] = useState(8080);
  const [gatewayPort, setGatewayPort] = useState(8000);
  const [authMode, setAuthMode] = useState<'anonymous' | 'dev_key'>('anonymous');
  const [aiModel, setAiModel] = useState('openai/gpt-oss-20b');
  const [groqKeyInput, setGroqKeyInput] = useState('');

  const [tab, setTab] = useState<TabKey>('explorer');
  const [showSettings, setShowSettings] = useState(false);
  const [busy, setBusy] = useState(false);
  const [logs, setLogs] = useState<{ engine: string[]; gateway: string[] } | null>(null);

  const [studioStatus, setStudioStatus] = useState<StudioStatus | null>(null);
  const [connected, setConnected] = useState(false);
  const [principal, setPrincipal] = useState<AuthPrincipal | null>(null);
  const [databases, setDatabases] = useState<string[]>([]);
  const [selectedDb, setSelectedDb] = useState('');
  const [collections, setCollections] = useState<string[]>([]);
  const [selectedCol, setSelectedCol] = useState('');
  const [metrics, setMetrics] = useState<DatabaseMetrics | null>(null);
  const [errorMsg, setErrorMsg] = useState('');

  const [newDbName, setNewDbName] = useState('');
  const [newColName, setNewColName] = useState('');

  const api = useMemo(() => new DashboardApiClient({ baseUrl, apiKey }), [baseUrl, apiKey]);
  const isAdmin = principal ? principal.role === 'admin' : false;
  const canWrite = principal ? principal.role === 'admin' || principal.role === 'writer' : false;

  useEffect(() => {
    document.documentElement.setAttribute('data-theme', theme);
    localStorage.setItem('nexus_theme', theme);
  }, [theme]);

  async function syncState(preferDb?: string, keyOverride?: string) {
    setErrorMsg('');
    try {
      const st = await studioRequest<StudioStatus>('GET', '/studio/api/status');
      setStudioStatus(st);
      if (!dataDir) setDataDir(st.default_data_dir);
      if (st.available_ai_models.length && !aiModel) setAiModel(st.available_ai_models[0]);
      if (!st.engine.healthy) {
        setConnected(false);
        setPrincipal(null);
        setDatabases([]);
        setSelectedDb('');
        setCollections([]);
        setSelectedCol('');
        setMetrics(null);
        return;
      }
    } catch {
      setStudioStatus(null);
    }

    const client =
      keyOverride !== undefined ? new DashboardApiClient({ baseUrl, apiKey: keyOverride }) : api;
    try {
      const h = await client.health();
      if (h.status !== 'ok') {
        setConnected(false);
        return;
      }
      const [me, dbList] = await Promise.all([client.authMe(), client.listDatabases()]);
      setConnected(true);
      setPrincipal(me);
      setDatabases(dbList.databases);

      const nextDb =
        preferDb && dbList.databases.includes(preferDb)
          ? preferDb
          : selectedDb && dbList.databases.includes(selectedDb)
          ? selectedDb
          : dbList.databases[0] ?? '';
      setSelectedDb(nextDb);
      if (nextDb) {
        await refreshDb(nextDb, undefined, client);
      } else {
        setCollections([]);
        setSelectedCol('');
        setMetrics(null);
      }
    } catch (err) {
      setConnected(false);
      setErrorMsg((err as Error).message);
    }
  }

  async function refreshDb(
    db = selectedDb,
    preferCol?: string,
    clientOverride?: DashboardApiClient
  ) {
    if (!db) return;
    const client = clientOverride ?? api;
    try {
      const [colResp, m] = await Promise.all([client.listCollections(db), client.getMetrics(db)]);
      setCollections(colResp.collections);
      setMetrics(m);
      const nextCol =
        preferCol && colResp.collections.includes(preferCol)
          ? preferCol
          : selectedCol && colResp.collections.includes(selectedCol)
          ? selectedCol
          : colResp.collections[0] ?? '';
      setSelectedCol(nextCol);
    } catch (err) {
      setErrorMsg((err as Error).message);
    }
  }

  useEffect(() => {
    void syncState();
  }, []);

  async function handleConnectToggle() {
    setBusy(true);
    setErrorMsg('');
    try {
      if (studioStatus) {
        if (connected) {
          await studioRequest('POST', '/studio/api/stack/stop', {});
          await syncState();
        } else {
          const res = await studioRequest<{ api_key?: string }>(
            'POST',
            '/studio/api/stack/start',
            {
              data_dir: dataDir || studioStatus.default_data_dir,
              engine_port: enginePort,
              gateway_port: gatewayPort,
              auth_mode: authMode,
              dev_api_key: apiKey,
              ai_model: aiModel,
              groq_api_key: groqKeyInput,
            }
          );
          if (groqKeyInput.trim()) setGroqKeyInput('');
          if (res.api_key) {
            setApiKey(res.api_key);
            await syncState(undefined, res.api_key);
          } else {
            await syncState();
          }
        }
      } else {
        await syncState();
      }
    } catch (err) {
      setErrorMsg((err as Error).message);
    } finally {
      setBusy(false);
    }
  }

  async function handleSeedStarter() {
    setBusy(true);
    setErrorMsg('');
    try {
      const resp = await fetch('/studio/api/seed', {
        method: 'POST',
        headers: {
          'Content-Type': 'application/json',
          ...(apiKey.trim() ? { Authorization: `Bearer ${apiKey.trim()}` } : {}),
        },
        body: JSON.stringify({ database: 'starter_app', collection: 'catalog_items' }),
      });
      const data = (await resp.json()) as { error?: { message?: string } };
      if (!resp.ok) throw new Error(data.error?.message ?? 'Failed creating sample database');
      await syncState('starter_app');
    } catch (err) {
      setErrorMsg((err as Error).message);
    } finally {
      setBusy(false);
    }
  }

  async function handleSaveGroqAndClose() {
    setErrorMsg('');
    try {
      if (studioStatus && groqKeyInput.trim()) {
        await studioRequest('POST', '/studio/api/groq-key', {
          groq_api_key: groqKeyInput,
          ai_model: aiModel,
        });
        setGroqKeyInput('');
      }
      setShowSettings(false);
      await syncState();
    } catch (err) {
      setErrorMsg((err as Error).message);
    }
  }

  return (
    <div>
      <header className="app-header">
        <div className="brand-group">
          <div className="logo-mark">N</div>
          <span className="brand-name">NexusDB</span>
          <span className={`status-pill ${connected ? 'live' : ''}`}>
            <span className="status-dot" />
            {connected ? 'Connected' : 'Disconnected'}
          </span>

          {connected && databases.length > 0 && (
            <select
              aria-label="Database"
              value={selectedDb}
              onChange={(e) => {
                const db = e.target.value;
                setSelectedDb(db);
                void refreshDb(db);
              }}
            >
              {databases.map((db) => (
                <option key={db} value={db}>
                  {db}
                </option>
              ))}
            </select>
          )}
        </div>

        <div className="header-actions">
          <select
            aria-label="Theme"
            value={theme}
            onChange={(e) => setTheme(e.target.value as ThemeName)}
          >
            <option value="obsidian">Obsidian</option>
            <option value="alabaster">Alabaster</option>
            <option value="forest">Forest</option>
            <option value="cobalt">Cobalt</option>
          </select>

          <button className="ghost" onClick={() => setShowSettings(true)}>
            Settings
          </button>

          <button
            className={connected && studioStatus ? 'danger-soft' : 'primary'}
            disabled={busy}
            onClick={handleConnectToggle}
          >
            {busy
              ? 'Working...'
              : connected
              ? studioStatus
                ? 'Disconnect'
                : 'Connected'
              : 'Connect'}
          </button>
        </div>
      </header>

      {!connected ? (
        <main className="welcome-wrap">
          <div className="welcome-card">
            <div className="logo-mark" style={{ width: 46, height: 46, fontSize: 22, margin: '0 auto' }}>
              N
            </div>
            <h1>Connect to NexusDB</h1>
            <p>
              Start both the C++20 storage engine and API intelligence gateway with a single click,
              or customize ports and keys in Settings.
            </p>
            {errorMsg && (
              <div className="notice error" style={{ textAlign: 'left' }}>
                <span>{errorMsg}</span>
              </div>
            )}
            <button
              className="primary hero-connect-btn"
              disabled={busy}
              onClick={handleConnectToggle}
            >
              {busy ? 'Connecting...' : 'Connect'}
            </button>
            <div style={{ marginTop: 14 }}>
              <button className="ghost small" onClick={() => setShowSettings(true)}>
                Configure Ports, Data Folder & Groq API Key
              </button>
            </div>
          </div>
        </main>
      ) : (
        <div className="workspace-shell">
          <aside className="sidebar">
            <div>
              <span className="section-label">Create Database</span>
              <form
                className="flex-row"
                onSubmit={async (e) => {
                  e.preventDefault();
                  if (!newDbName.trim()) return;
                  try {
                    const n = newDbName.trim();
                    await api.createDatabase(n);
                    setNewDbName('');
                    await syncState(n);
                  } catch (err) {
                    setErrorMsg((err as Error).message);
                  }
                }}
              >
                <input
                  placeholder="database name"
                  value={newDbName}
                  onChange={(e) => setNewDbName(e.target.value)}
                  style={{ flex: 1, minWidth: 0 }}
                />
                <button className="ghost small" type="submit" disabled={!isAdmin}>
                  +
                </button>
              </form>
            </div>

            <div>
              <span className="section-label">
                Collections {selectedDb ? `(${collections.length})` : ''}
              </span>
              <div className="col-list">
                {collections.map((c) => (
                  <button
                    key={c}
                    className={`col-item ${selectedCol === c ? 'active' : ''}`}
                    onClick={() => setSelectedCol(c)}
                  >
                    <span>{c}</span>
                    {metrics?.collections.find((cm) => cm.collection === c) && (
                      <span className="muted" style={{ fontSize: 11.5 }}>
                        {metrics.collections.find((cm) => cm.collection === c)?.document_count}
                      </span>
                    )}
                  </button>
                ))}
                {collections.length === 0 && <span className="muted">No collections yet.</span>}
              </div>

              {selectedDb && (
                <form
                  className="flex-row"
                  style={{ marginTop: 10 }}
                  onSubmit={async (e) => {
                    e.preventDefault();
                    if (!newColName.trim()) return;
                    try {
                      const c = newColName.trim();
                      await api.createCollection(selectedDb, c);
                      setNewColName('');
                      await refreshDb(selectedDb, c);
                    } catch (err) {
                      setErrorMsg((err as Error).message);
                    }
                  }}
                >
                  <input
                    placeholder="new collection"
                    value={newColName}
                    onChange={(e) => setNewColName(e.target.value)}
                    style={{ flex: 1, minWidth: 0 }}
                  />
                  <button className="ghost small" type="submit" disabled={!isAdmin}>
                    +
                  </button>
                </form>
              )}
            </div>

            {studioStatus && databases.length === 0 && (
              <div className="panel" style={{ padding: 12, marginBottom: 0 }}>
                <span className="muted" style={{ display: 'block', marginBottom: 8 }}>
                  Empty workspace. Want instant sample data?
                </span>
                <button className="primary small" disabled={busy} onClick={handleSeedStarter}>
                  Load Sample Dataset
                </button>
              </div>
            )}
          </aside>

          <main className="main-area">
            {errorMsg && (
              <div className="notice error" role="alert">
                <span>{errorMsg}</span>
                <button className="ghost small" onClick={() => setErrorMsg('')}>
                  Dismiss
                </button>
              </div>
            )}

            <nav className="nav-tabs">
              {(
                [
                  ['explorer', 'Explorer'],
                  ['query', 'Query & Indexes'],
                  ['schema', 'Schema & Import'],
                  ['intelligence', 'AI & Search'],
                  ['connect', 'Health & Connect'],
                ] as Array<[TabKey, string]>
              ).map(([k, label]) => (
                <button
                  key={k}
                  className={`nav-tab ${tab === k ? 'active' : ''}`}
                  onClick={() => {
                    setErrorMsg('');
                    setTab(k);
                  }}
                >
                  {label}
                </button>
              ))}
            </nav>

            {tab !== 'connect' && (!selectedDb || !selectedCol) && (
              <div className="panel" style={{ textAlign: 'center', padding: 40 }}>
                <h3 style={{ margin: '0 0 8px 0' }}>Create a database & collection</h3>
                <p className="muted" style={{ margin: '0 0 16px 0' }}>
                  Use the sidebar to create your first database and collection, or load sample data.
                </p>
                {studioStatus && (
                  <button className="primary" disabled={busy} onClick={handleSeedStarter}>
                    Create Starter Database
                  </button>
                )}
              </div>
            )}

            {selectedDb && selectedCol && tab === 'explorer' && (
              <ExplorerView
                api={api}
                database={selectedDb}
                collection={selectedCol}
                canWrite={canWrite}
                onRefreshMetrics={() => refreshDb(selectedDb)}
                onError={setErrorMsg}
              />
            )}

            {selectedDb && selectedCol && tab === 'query' && (
              <QueryView
                api={api}
                database={selectedDb}
                collection={selectedCol}
                isAdmin={isAdmin}
                onRefreshMetrics={() => refreshDb(selectedDb)}
                onError={setErrorMsg}
              />
            )}

            {selectedDb && selectedCol && tab === 'schema' && (
              <SchemaImportView
                api={api}
                database={selectedDb}
                collection={selectedCol}
                isAdmin={isAdmin}
                canWrite={canWrite}
                onRefreshMetrics={() => refreshDb(selectedDb)}
                onError={setErrorMsg}
              />
            )}

            {selectedDb && selectedCol && tab === 'intelligence' && (
              <IntelligenceView
                api={api}
                database={selectedDb}
                collection={selectedCol}
                canWrite={canWrite}
                onRefreshMetrics={() => refreshDb(selectedDb)}
                onError={setErrorMsg}
              />
            )}

            {tab === 'connect' && (
              <ConnectHealthView
                api={api}
                database={selectedDb}
                collection={selectedCol}
                metrics={metrics}
                isAdmin={isAdmin}
                hasApiKey={Boolean(apiKey.trim())}
                endpointUrl={baseUrl}
                studioStatus={studioStatus}
                onRefresh={() => refreshDb(selectedDb)}
                onError={setErrorMsg}
              />
            )}
          </main>
        </div>
      )}

      {showSettings && (
        <div className="modal-backdrop" onClick={() => setShowSettings(false)}>
          <div className="modal-card" onClick={(e) => e.stopPropagation()}>
            <div className="panel-head">
              <h3 className="panel-title">Connection & Runtime Settings</h3>
              <button className="ghost small" onClick={() => setShowSettings(false)}>
                Close
              </button>
            </div>

            {studioStatus ? (
              <>
                <div className="field-group">
                  <label>Data Directory</label>
                  <input value={dataDir} onChange={(e) => setDataDir(e.target.value)} />
                </div>
                <div className="equal-2">
                  <div className="field-group">
                    <label>Engine Port</label>
                    <input
                      type="number"
                      value={enginePort}
                      onChange={(e) => setEnginePort(Number(e.target.value))}
                    />
                  </div>
                  <div className="field-group">
                    <label>Gateway Port</label>
                    <input
                      type="number"
                      value={gatewayPort}
                      onChange={(e) => setGatewayPort(Number(e.target.value))}
                    />
                  </div>
                </div>
                <div className="equal-2">
                  <div className="field-group">
                    <label>Access Mode</label>
                    <select
                      value={authMode}
                      onChange={(e) => setAuthMode(e.target.value as 'anonymous' | 'dev_key')}
                    >
                      <option value="anonymous">Local Dev (No Auth)</option>
                      <option value="dev_key">API Key Protected</option>
                    </select>
                  </div>
                  <div className="field-group">
                    <label>Groq Open-Source Model</label>
                    <select value={aiModel} onChange={(e) => setAiModel(e.target.value)}>
                      {studioStatus.available_ai_models.map((m) => (
                        <option key={m} value={m}>
                          {m}
                        </option>
                      ))}
                    </select>
                  </div>
                </div>
              </>
            ) : (
              <div className="field-group">
                <label>Gateway / Server URL</label>
                <input value={baseUrl} onChange={(e) => setBaseUrl(e.target.value)} />
              </div>
            )}

            <div className="field-group">
              <label>Database API Key (optional)</label>
              <input
                type="password"
                placeholder="Bearer token if server auth is enabled"
                value={apiKey}
                onChange={(e) => setApiKey(e.target.value)}
              />
            </div>

            <div className="field-group">
              <label>
                Groq API Key ({studioStatus?.groq_key_configured ? 'Saved in ~/.nexusdb/.env' : 'Not set'})
              </label>
              <input
                type="password"
                placeholder="gsk_... (saved locally)"
                value={groqKeyInput}
                onChange={(e) => setGroqKeyInput(e.target.value)}
              />
            </div>

            <div className="flex-row" style={{ justifyContent: 'space-between', marginTop: 14 }}>
              {studioStatus ? (
                <button
                  className="ghost small"
                  onClick={async () => {
                    const res = await studioRequest<{ engine: string[]; gateway: string[] }>(
                      'GET',
                      '/studio/api/logs'
                    );
                    setLogs(res);
                  }}
                >
                  View Service Logs
                </button>
              ) : (
                <span />
              )}
              <button className="primary" onClick={handleSaveGroqAndClose}>
                Save Settings
              </button>
            </div>

            {logs && (
              <div style={{ marginTop: 14 }}>
                <span className="section-label">Gateway & Engine Logs</span>
                <pre className="code-box" style={{ maxHeight: 160 }}>
                  {[...logs.engine.slice(-10), '---', ...logs.gateway.slice(-10)].join('\n')}
                </pre>
              </div>
            )}
          </div>
        </div>
      )}
    </div>
  );
}
