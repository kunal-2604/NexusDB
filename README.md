# NexusDB

A single-node, disk-backed document NoSQL database written in **C++20**, bundled with **NexusDB Studio** (React + TypeScript), a unified `nexus` developer CLI, hybrid semantic vector search, and optional Groq natural-language queries.

---

## Install with Windows Setup (`NexusDB-Setup.exe`)

### Option A — Download Prebuilt Installer (GitHub Releases)
1. Download **`NexusDB-Setup.exe`** from the latest **Releases** page on GitHub (requires Python `3.11+` installed on the machine for Studio/CLI helpers).
2. Double-click **`NexusDB-Setup.exe`** to open the Setup Wizard and choose an install mode:
   - **Studio + CLI (Recommended):** Installs **NexusDB Studio** (Desktop & Start Menu app) and registers `nexus`, `nexus_db`, and `nexus_server` on your User `PATH`.
   - **Studio Only:** Installs the **NexusDB Studio** Desktop & Start Menu app without modifying your terminal `PATH`.
3. Click **Install NexusDB**.
4. Open **NexusDB Studio** from your Desktop/Start Menu and click **`Connect`** to start the database engine and gateway in one click.

*(Headless / scripted `.exe` install: `NexusDB-Setup.exe -Silent -Mode Full` or `-Mode StudioOnly`.)*

### Option B — Build & Run the Installer from This Repository

#### Windows
Build the standalone `NexusDB-Setup.exe` (output to `build\NexusDB-Setup.exe`):
```powershell
powershell -ExecutionPolicy Bypass -File scripts\build_installer.ps1
.\build\NexusDB-Setup.exe
```
Or install directly from source without building a bundle:
```powershell
powershell -ExecutionPolicy Bypass -File scripts\install.ps1 -Mode Full         # Studio + CLI
powershell -ExecutionPolicy Bypass -File scripts\install.ps1 -Mode StudioOnly   # Studio Only
```

#### Linux / macOS
```bash
./scripts/build.sh
(cd dashboard && npm install && npm run build)
./scripts/install.sh --mode full          # or --mode studio-only
```

---

## Using `nexus` CLI & Studio

After installing (`Studio + CLI`):
```powershell
nexus studio       # Launch NexusDB Studio UI
nexus start        # Start Storage Engine (:8080) and Gateway (:8000)
nexus status       # Show running status, ports, and Groq key state
nexus connect      # Print Python SDK, FastAPI, Node.js, and cURL examples
nexus db           # Open interactive nexus_db REPL shell
nexus stop         # Gracefully stop background services
```

### Enabling Natural Language AI (`GROQ_API_KEY`)
Semantic Search (`LocalHashEmbeddingProvider`) works 100% offline with zero external keys.  
For Natural Language AI (`Ask AI`) and `Agent` workflows using Groq free open-source models (`openai/gpt-oss-20b`, `qwen/qwen3.8-27b`):
- Open **Settings** in NexusDB Studio and save your **`GROQ_API_KEY`**, or set `GROQ_API_KEY=...` inside `%USERPROFILE%\.nexusdb\.env` (or `intelligence\.env`).
- Ensure your machine/network allows outbound DNS/HTTPS to `api.groq.com`.

---

## Backend Integration Example (Python SDK)

```python
from nexus_intelligence.sdk import NexusClient

with NexusClient("http://127.0.0.1:8000") as client:
    db = client.create_database("app_prod") if "app_prod" not in client.list_databases() else client.database("app_prod")
    orders = db.create_collection("orders") if "orders" not in db.list_collections() else db.collection("orders")

    orders.create_index("idx_customer", "customer_id", index_type="hash")
    orders.insert({"customer_id": "cust_42", "status": "paid", "total_cents": 19900})

    paid = orders.find({"customer_id": "cust_42"}, limit=20)
    orders.semantic_index(text_fields=["status"])
```

---

## Backup, Restore & Architecture Highlights

```powershell
# Online backup via HTTP API (admin)
POST /v1/databases/{db}/backup

# Offline CLI backup & SHA-256 verified restore
nexus db --db .\my_db backup .\backups\snap_01
nexus db --db .\restored_db restore .\backups\snap_01
```

- **Storage Format:** `4 KiB` CRC-32 slotted pages (`kStorageFormatVersion = 1`), LRU buffer pool, Hash & B+Tree secondary indexes, ARIES-style WAL (`wal/nexus.wal`).
- **Security:** SHA-256 hashed API keys with constant-time compare, `reader`/`writer`/`admin` RBAC, read-only validated AI queries, and human-approval gates for agent writes.
- **Reproducible Benchmarks:** `python benchmarks/run_benchmarks.py --out-dir .\bench_out`
