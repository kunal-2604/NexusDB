export interface ApiErrorShape {
  code: string;
  message: string;
  detail?: string;
}

export class NexusApiError extends Error {
  status: number;
  code: string;
  detail: string;

  constructor(status: number, code: string, message: string, detail = '') {
    super(message);
    this.name = 'NexusApiError';
    this.status = status;
    this.code = code;
    this.detail = detail;
  }
}

export interface AuthPrincipal {
  principal_id: string;
  role: 'reader' | 'writer' | 'admin';
  auth_enabled: boolean;
  allowed_databases: string[];
  allowed_collections: string[];
}

export interface CollectionMetrics {
  collection: string;
  document_count: number;
  index_count: number;
  indexes: Array<{
    name: string;
    field_path: string;
    type: string;
    unique: boolean;
  }>;
  schema_version: number;
  validation_mode: string;
  drift_event_count: number;
  storage_stats: {
    page_reads: number;
    page_writes: number;
    cache_hits: number;
    cache_misses: number;
    cache_hit_ratio: number;
  } | null;
}

export interface DatabaseMetrics {
  database: string;
  persistent: boolean;
  collection_count: number;
  total_documents: number;
  total_indexes: number;
  wal: {
    flushed_lsn: number;
    last_lsn: number;
    active_transaction: boolean;
  };
  buffer_pool: {
    page_reads: number;
    page_writes: number;
    cache_hits: number;
    cache_misses: number;
    cache_hit_ratio: number;
  };
  recovery: {
    wal_existed: boolean;
    committed_txns: number;
    aborted_txns: number;
    redo_pages_applied: number;
    undo_pages_applied: number;
  };
  collections: CollectionMetrics[];
}

export interface IndexRecommendation {
  database: string;
  collection: string;
  field_path: string;
  recommended_type: 'hash' | 'btree';
  suggested_name: string;
  reason: string;
  priority: string;
  requires_approval: boolean;
  apply_payload: {
    name: string;
    field_path: string;
    type: string;
    unique: boolean;
  };
}

export interface ConnectionConfig {
  baseUrl: string;
  apiKey: string;
}

function enc(seg: string): string {
  return encodeURIComponent(seg);
}

export class DashboardApiClient {
  private readonly baseUrl: string;
  private readonly apiKey: string;

  constructor(cfg: ConnectionConfig) {
    this.baseUrl = cfg.baseUrl.replace(/\/+$/, '');
    this.apiKey = cfg.apiKey.trim();
  }

  private async request<T>(method: string, path: string, body?: unknown): Promise<T> {
    const headers: Record<string, string> = {};
    if (this.apiKey) {
      headers['Authorization'] = `Bearer ${this.apiKey}`;
    }
    let payload: string | undefined;
    if (body !== undefined) {
      headers['Content-Type'] = 'application/json';
      payload = JSON.stringify(body);
    }
    const resp = await fetch(`${this.baseUrl}${path}`, {
      method,
      headers,
      body: payload,
    });
    const text = await resp.text();
    let parsed: Record<string, unknown> = {};
    if (text) {
      try {
        parsed = JSON.parse(text) as Record<string, unknown>;
      } catch {
        if (!resp.ok) {
          throw new NexusApiError(resp.status, `HTTP_${resp.status}`, text);
        }
      }
    }
    if (!resp.ok) {
      const errObj = (parsed.error ?? {}) as Partial<ApiErrorShape>;
      throw new NexusApiError(
        resp.status,
        String(errObj.code ?? `HTTP_${resp.status}`),
        String(errObj.message ?? `HTTP ${resp.status} request failed`),
        String(errObj.detail ?? '')
      );
    }
    return parsed as T;
  }

  health() {
    return this.request<{ status: string; engine?: { version?: string } }>('GET', '/v1/health');
  }

  authMe() {
    return this.request<AuthPrincipal>('GET', '/v1/auth/me');
  }

  listDatabases() {
    return this.request<{ databases: string[] }>('GET', '/v1/databases');
  }

  createDatabase(name: string) {
    return this.request<{ name: string; created: boolean }>('POST', '/v1/databases', { name });
  }

  listCollections(db: string) {
    return this.request<{ collections: string[] }>('GET', `/v1/databases/${enc(db)}/collections`);
  }

  createCollection(db: string, name: string) {
    return this.request<{ name: string; created: boolean }>(
      'POST',
      `/v1/databases/${enc(db)}/collections`,
      { name }
    );
  }

  getMetrics(db: string) {
    return this.request<DatabaseMetrics>('GET', `/v1/databases/${enc(db)}/metrics`);
  }

  checkpoint(db: string) {
    return this.request<{ flushed_lsn: number }>('POST', `/v1/databases/${enc(db)}/checkpoint`, {});
  }

  backup(db: string, name?: string) {
    return this.request<Record<string, unknown>>(
      'POST',
      `/v1/databases/${enc(db)}/backup`,
      name ? { name } : {}
    );
  }

  insertDocument(db: string, col: string, doc: Record<string, unknown>) {
    return this.request<Record<string, unknown>>(
      'POST',
      `/v1/databases/${enc(db)}/collections/${enc(col)}/documents`,
      doc
    );
  }

  updateDocument(db: string, col: string, id: string, patch: Record<string, unknown>) {
    return this.request<Record<string, unknown>>(
      'PATCH',
      `/v1/databases/${enc(db)}/collections/${enc(col)}/documents/${enc(id)}`,
      patch
    );
  }

  deleteDocument(db: string, col: string, id: string) {
    return this.request<Record<string, unknown>>(
      'DELETE',
      `/v1/databases/${enc(db)}/collections/${enc(col)}/documents/${enc(id)}`
    );
  }

  runQuery(
    db: string,
    col: string,
    body: {
      operation: 'find' | 'explain';
      filter?: Record<string, unknown>;
      projection?: Record<string, number>;
      sort?: Record<string, number>;
      limit?: number;
      skip?: number;
    }
  ) {
    return this.request<Record<string, unknown>>(
      'POST',
      `/v1/databases/${enc(db)}/collections/${enc(col)}/query`,
      body
    );
  }

  listIndexes(db: string, col: string) {
    return this.request<{
      indexes: Array<{ name: string; field_path: string; type: string; unique: boolean }>;
    }>('GET', `/v1/databases/${enc(db)}/collections/${enc(col)}/indexes`);
  }

  createIndex(
    db: string,
    col: string,
    body: { name: string; field_path: string; type: string; unique?: boolean }
  ) {
    return this.request<Record<string, unknown>>(
      'POST',
      `/v1/databases/${enc(db)}/collections/${enc(col)}/indexes`,
      body
    );
  }

  dropIndex(db: string, col: string, indexName: string) {
    return this.request<Record<string, unknown>>(
      'DELETE',
      `/v1/databases/${enc(db)}/collections/${enc(col)}/indexes/${enc(indexName)}`
    );
  }

  getSchema(db: string, col: string) {
    return this.request<Record<string, unknown>>(
      'GET',
      `/v1/databases/${enc(db)}/collections/${enc(col)}/schema`
    );
  }

  setSchemaRules(db: string, col: string, rules: Record<string, unknown>) {
    return this.request<Record<string, unknown>>(
      'PUT',
      `/v1/databases/${enc(db)}/collections/${enc(col)}/schema/rules`,
      rules
    );
  }

  getDriftEvents(db: string, col: string) {
    return this.request<{ drift_events: Array<Record<string, unknown>> }>(
      'GET',
      `/v1/databases/${enc(db)}/collections/${enc(col)}/schema/drift`
    );
  }

  previewIngestion(body: {
    database: string;
    collection: string;
    content: string;
    format: 'jsonl' | 'csv' | 'json';
    limit?: number;
  }) {
    return this.request<Record<string, unknown>>('POST', '/v1/ingestion/preview', body);
  }

  runIngestionJob(body: {
    database: string;
    collection: string;
    content: string;
    format: 'jsonl' | 'csv' | 'json';
    batch_size?: number;
    idempotency?: 'skip' | 'fail';
  }) {
    return this.request<Record<string, unknown>>('POST', '/v1/ingestion/jobs', body);
  }

  listIngestionJobs() {
    return this.request<{ jobs: Array<Record<string, unknown>> }>('GET', '/v1/ingestion/jobs');
  }

  aiQuery(body: { database: string; question: string; max_limit?: number }) {
    return this.request<Record<string, unknown>>('POST', '/v1/ai/query', body);
  }

  aiSchema(body: { database: string; collection: string; offline: boolean }) {
    return this.request<Record<string, unknown>>('POST', '/v1/ai/schema', body);
  }

  semanticStatus(db: string, col: string) {
    const qs = new URLSearchParams({ database: db, collection: col });
    return this.request<Record<string, unknown>>('GET', `/v1/semantic/status?${qs.toString()}`);
  }

  semanticIndex(body: {
    database: string;
    collection: string;
    text_fields?: string[];
    model_id?: string;
    model_version?: string;
    dimension?: number;
    reindex?: boolean;
  }) {
    const endpoint = body.reindex ? '/v1/semantic/reindex' : '/v1/semantic/index';
    return this.request<Record<string, unknown>>('POST', endpoint, body);
  }

  semanticSearch(body: {
    database: string;
    collection: string;
    query: string;
    top_k?: number;
    filter?: Record<string, unknown>;
    refresh_stale?: boolean;
  }) {
    return this.request<Record<string, unknown>>('POST', '/v1/semantic/search', body);
  }

  recommendIndexes(db: string, col: string) {
    return this.request<{
      observed_queries_analyzed: number;
      recommendations: IndexRecommendation[];
    }>('POST', '/v1/recommendations/indexes', { database: db, collection: col });
  }

  runAgent(body: {
    database: string;
    collection?: string;
    goal: string;
    allowed_tools?: string[];
    approved_actions?: Array<{ tool: string; arguments: Record<string, unknown> }>;
  }) {
    return this.request<Record<string, unknown>>('POST', '/v1/agent/run', body);
  }
}

export interface StudioStatus {
  home_dir: string;
  default_data_dir: string;
  binaries: {
    nexus_server: string | null;
    nexus_db: string | null;
    dashboard_dir: string | null;
  };
  groq_key_configured: boolean;
  available_ai_models: string[];
  engine: {
    running?: boolean;
    healthy?: boolean;
    pid?: number;
    url: string;
    port: number;
    data_dir: string;
    auth_mode: string;
  };
  gateway: {
    running?: boolean;
    healthy?: boolean;
    pid?: number;
    url: string;
    port: number;
    ai_model: string;
  };
}

export async function studioRequest<T>(method: string, path: string, body?: unknown): Promise<T> {
  const opts: RequestInit = { method };
  if (body !== undefined) {
    opts.headers = { 'Content-Type': 'application/json' };
    opts.body = JSON.stringify(body);
  }
  const resp = await fetch(path, opts);
  const text = await resp.text();
  const parsed = text ? (JSON.parse(text) as Record<string, unknown>) : {};
  if (!resp.ok) {
    const err = (parsed.error ?? {}) as Partial<ApiErrorShape>;
    throw new NexusApiError(
      resp.status,
      String(err.code ?? `HTTP_${resp.status}`),
      String(err.message ?? `Request failed (${resp.status})`)
    );
  }
  return parsed as T;
}
